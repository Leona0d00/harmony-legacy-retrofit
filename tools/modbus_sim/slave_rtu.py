#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Modbus RTU 从站模拟器，支持在线人工调值、一阶热过程模型（SIL）与故障注入。

典型用法：
  python tools/modbus_sim/slave_rtu.py --port /tmp/ttyV0 --plant --interactive
"""

import argparse
from decimal import Decimal, InvalidOperation, ROUND_HALF_UP
import json
import random
import shlex
import sys
import threading
import time
from pathlib import Path

import paho.mqtt.client as mqtt
from pymodbus.datastore import (
    ModbusSequentialDataBlock,
    ModbusServerContext,
    ModbusSlaveContext,
)

TOOLS_DIR = Path(__file__).resolve().parent.parent
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

from common_config import add_common_args, load_merged_config  # noqa: E402
from managed_server import ManagedModbusServer, TrackedCoilDataBlock  # noqa: E402

POINTS = {
    "温度": (0, 10, "℃"),
    "湿度": (1, 10, "%RH"),
    "状态": (2, 1, ""),
}


def build_context(cfg):
    """按配置构建 Modbus 从站数据上下文与可追踪线圈块。

    Returns:
        二元组 (context, coil_block)。
    """
    modbus = cfg.get("modbus", {})
    registers = cfg.get("registers", {})
    coils = cfg.get("coils", {})
    base = registers.get("base_address", 0)
    values = list(registers.get("initial_values", [235, 560, 1, 0, 0, 0, 0, 0]))
    coil_base = coils.get("base_address", 0)
    coil_vals = [bool(v) for v in coils.get("initial_values", [False] * 16)]
    if len(coil_vals) < 16:
        coil_vals.extend([False] * (16 - len(coil_vals)))

    hr_block = ModbusSequentialDataBlock(base, values)
    coil_block = TrackedCoilDataBlock(coil_base, coil_vals)
    try:
        # pymodbus 3.0 ~ 3.7 支持 zero_mode
        slave = ModbusSlaveContext(
            hr=hr_block,
            ir=hr_block,
            co=coil_block,
            di=ModbusSequentialDataBlock(0, [False] * 16),
            zero_mode=True,
        )
    except TypeError:
        # pymodbus >= 3.8 移除 zero_mode，内部固定 1 基寻址，需 +1 对齐 0 基地址
        hr_block = ModbusSequentialDataBlock(base + 1, values)
        coil_block = TrackedCoilDataBlock(coil_base + 1, coil_vals)
        slave = ModbusSlaveContext(
            hr=hr_block,
            ir=hr_block,
            co=coil_block,
            di=ModbusSequentialDataBlock(1, [False] * 16),
        )
    ctx = ModbusServerContext(slaves={modbus.get("unit_id", 1): slave}, single=False)
    return ctx, coil_block


class PlantModel:
    """一阶热过程被控对象模型：温度仅受热负载与线圈 0x0000 冷却状态驱动。"""

    def __init__(self, server, base_address, plant_cfg):
        self.server = server
        self.base_address = base_address
        self.dt_s = float(plant_cfg.get("dt_s", 0.2))
        self.t_amb = float(plant_cfg.get("t_amb", 24.0))
        self.t_eq_off = float(plant_cfg.get("t_eq_off", 90.0))
        self.tau_off = float(plant_cfg.get("tau_off_s", 60.0))
        self.t_eq_on = float(plant_cfg.get("t_eq_on", 45.0))
        self.tau_on = float(plant_cfg.get("tau_on_s", 45.0))
        self.noise_std = float(plant_cfg.get("noise_std", 0.05))
        self.speed = float(plant_cfg.get("speed", 1.0))

        self.enabled = False
        self.load_active = False
        self.sensor_frozen = False
        self.temp_c = 23.5
        self._last_coil = None
        self._start_ts = time.time()
        self._stop_evt = threading.Event()
        self._lock = threading.Lock()
        self._thread = None

    def start(self, enabled=True):
        """启动热模型后台步进线程。"""
        self.enabled = bool(enabled)
        self._start_ts = time.time()
        self._thread = threading.Thread(target=self._loop, name="thermal-plant", daemon=True)
        self._thread.start()

    def stop(self):
        """停止热模型线程。"""
        self._stop_evt.set()
        if self._thread is not None:
            self._thread.join(timeout=2)

    def set_load(self, active, target_eq=None):
        """开启或关闭外部热负载。"""
        with self._lock:
            self.load_active = bool(active)
            if target_eq is not None:
                self.t_eq_off = float(target_eq)

    def inject_temp(self, temp_c):
        """设置当前热过程温度（用于快速预设演示起点）。"""
        with self._lock:
            self.temp_c = max(0.0, min(120.0, float(temp_c)))

    def reset(self):
        """恢复环境基准温度与正常状态。"""
        with self._lock:
            self.load_active = False
            self.sensor_frozen = False
            self.temp_c = self.t_amb
        self.server.set_coil_stuck(False, False)
        self.server.set_coils(0, [False])
        self.server.set_registers(self.base_address, [int(round(self.t_amb * 10))])
        self.server.set_registers(self.base_address + 3, [0])

    def _loop(self):
        while not self._stop_evt.wait(self.dt_s):
            with self._lock:
                if not self.enabled:
                    continue
                eff_dt = self.dt_s * max(0.1, self.speed)
                load_on = self.load_active
                frozen = self.sensor_frozen
                t_eq_off = self.t_eq_off
                t_eq_on = self.t_eq_on
                t_amb = self.t_amb
                tau_off = self.tau_off
                tau_on = self.tau_on
                noise_std = self.noise_std

            try:
                coil_on = self.server.get_coils(0, 1)[0]
                pwr_reg = self.server.get_registers(self.base_address + 3, 1)[0]
            except Exception:
                continue

            eff_pwr = max(0, min(100, int(pwr_reg))) if coil_on else 0
            if coil_on and eff_pwr == 0:
                eff_pwr = 100  # 兼容仅写线圈未写功率寄存器的纯开关场景

            if self._last_coil is not None and coil_on != self._last_coil:
                elapsed = time.time() - self._start_ts
                print(
                    "[plant] coil {}->{} power={}% @{:.1f}s (T={:.1f}℃)".format(
                        int(self._last_coil), int(coil_on), eff_pwr, elapsed, self.temp_c
                    ),
                    flush=True,
                )
            self._last_coil = coil_on

            with self._lock:
                # 连续功率热模型：冷却能力与风机输出功率（0..100%）成正比
                p_ratio = eff_pwr / 100.0
                base_eq = t_eq_off if load_on else t_amb
                cool_span = max(0.0, t_eq_off - t_eq_on)
                target_eq = max(t_amb, base_eq - p_ratio * cool_span)
                tau = tau_on if p_ratio > 0.0 else tau_off
                self.temp_c += (eff_dt / tau) * (target_eq - self.temp_c)
                self.temp_c = max(0.0, min(120.0, self.temp_c))
                noisy = self.temp_c + (random.gauss(0.0, noise_std) if noise_std > 0 else 0.0)
                raw = max(0, min(1200, int(round(noisy * 10.0))))

            if not frozen:
                try:
                    self.server.set_registers(self.base_address, [raw])
                except Exception:
                    pass


def show_state(server, plant, base_address, register_count, alarm_threshold):
    """打印当前点位值、线圈状态与热模型参数。"""
    values = server.get_registers(base_address, register_count)
    coil_on = server.get_coils(0, 1)[0]
    for name, (offset, scale, unit) in POINTS.items():
        if offset >= len(values):
            continue
        raw = values[offset]
        val_s = "{:.1f}".format(raw / scale) if scale > 1 else str(raw)
        flag = "（越限）" if name == "温度" and raw >= alarm_threshold else ""
        print("{}：{}{}（raw={}）{}".format(name, val_s, unit, raw, flag))
    stuck = server.coil_block.stuck_enabled if server.coil_block else False
    print(
        "执行器线圈 0x0000：{} | plant={} | load={} | freeze={} | stuck={} | speed={}x".format(
            "ON(1)" if coil_on else "OFF(0)",
            "ON" if plant.enabled else "OFF",
            "ON" if plant.load_active else "OFF",
            "ON" if plant.sensor_frozen else "OFF",
            "ON" if stuck else "OFF",
            plant.speed,
        )
    )


def parse_raw(value):
    """解析 16 位无符号寄存器原始值。"""
    raw = int(value, 0)
    if raw < 0 or raw > 65535:
        raise ValueError("寄存器值必须在 0..65535 范围内")
    return raw


def scaled_raw(value, scale, maximum=None):
    """将工程量按缩放因子转为无符号原始值。"""
    try:
        dec = Decimal(value)
    except InvalidOperation as err:
        raise ValueError("数值格式无效") from err
    if dec < 0 or (maximum is not None and dec > maximum):
        raise ValueError("数值超出允许范围")
    return int((dec * scale).quantize(Decimal("1"), rounding=ROUND_HALF_UP))


def attach_mqtt_sim_bridge(cfg, server, plant):
    """订阅 iot/dev01/sim 主题，允许 Web 看板通过 MQTT 注入演示场景或故障。"""
    mqtt_cfg = cfg.get("mqtt", {})
    sim_topic = mqtt_cfg.get("sim_topic", "iot/dev01/sim")
    client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id="retrofit_sim_bridge")

    def on_connect(cli, userdata, flags, reason_code, properties):
        cli.subscribe(sim_topic, qos=0)

    def on_message(cli, userdata, msg):
        try:
            data = json.loads(msg.payload.decode("utf-8"))
        except Exception:
            return
        action = data.get("action", "")
        if action == "heat":
            plant.enabled = True
            plant.set_load(True)
            if "temp" in data:
                plant.inject_temp(float(data["temp"]))
            print("[sim-mqtt] 触发热负载升温", flush=True)
        elif action == "cool_load_off":
            plant.set_load(False)
            print("[sim-mqtt] 关闭外部热负载", flush=True)
        elif action == "stuck":
            on = bool(data.get("enabled", True))
            server.set_coil_stuck(on, bool(data.get("value", False)))
            print("[sim-mqtt] 继电器粘连={}".format(on), flush=True)
        elif action == "freeze":
            plant.sensor_frozen = bool(data.get("enabled", True))
            print("[sim-mqtt] 传感器冻结={}".format(plant.sensor_frozen), flush=True)
        elif action == "speed":
            plant.speed = max(0.5, min(20.0, float(data.get("value", 1.0))))
            print("[sim-mqtt] 仿真倍速={}x".format(plant.speed), flush=True)
        elif action == "reset":
            plant.reset()
            print("[sim-mqtt] 重置热模型与故障状态", flush=True)

    client.on_connect = on_connect
    client.on_message = on_message
    try:
        client.connect(mqtt_cfg.get("broker", "127.0.0.1"), int(mqtt_cfg.get("port", 1883)), keepalive=30)
        client.loop_start()
        return client
    except Exception:
        return None


def run_interactive(server, plant, base_addr, init_vals, alarm_max):
    """交互命令行主循环。"""
    print("交互命令：show / temp <℃> / humidity <%RH> / status <v> / alarm / normal")
    print("闭环命令：plant on|off / load up|0 / stuck on|off / freeze on|off / speed <x> / quit")
    while True:
        try:
            line = input("sim> ").strip()
        except (EOFError, KeyboardInterrupt):
            print()
            break
        if not line:
            continue
        parts = shlex.split(line)
        cmd = parts[0].lower()
        try:
            if cmd in ("quit", "exit"):
                break
            elif cmd == "help":
                print("show | temp <℃> | humidity <%RH> | status <v> | set <addr> <raw>")
                print("alarm | normal | plant on|off | load up|0 | stuck on|off | freeze on|off | speed <x> | quit")
            elif cmd == "show":
                show_state(server, plant, base_addr, len(init_vals), alarm_max)
            elif cmd == "temp" and len(parts) == 2:
                val = float(parts[1])
                if plant.enabled:
                    plant.inject_temp(val)
                server.set_registers(base_addr, [scaled_raw(parts[1], 10, Decimal("6553.5"))])
                print("温度已设为 {:.1f}℃".format(val))
            elif cmd == "humidity" and len(parts) == 2:
                server.set_registers(base_addr + 1, [scaled_raw(parts[1], 10, Decimal("100"))])
                print("湿度已更新")
            elif cmd == "status" and len(parts) == 2:
                server.set_registers(base_addr + 2, [parse_raw(parts[1])])
                print("状态已更新")
            elif cmd == "set" and len(parts) == 3:
                server.set_registers(parse_raw(parts[1]), [parse_raw(parts[2])])
                print("寄存器已更新")
            elif cmd == "alarm":
                if plant.enabled:
                    plant.inject_temp(85.0)
                    plant.set_load(True)
                server.set_registers(base_addr, [850])
                print("已注入越限温度 85.0℃（raw=850）")
            elif cmd == "normal":
                plant.reset()
                server.set_registers(base_addr, list(init_vals))
                print("已恢复初值")
            elif cmd == "plant" and len(parts) == 2:
                plant.enabled = parts[1].lower() == "on"
                print("热模型 plant={}".format("ON" if plant.enabled else "OFF"))
            elif cmd == "load" and len(parts) == 2:
                plant.set_load(parts[1].lower() in ("up", "on", "1"))
                print("外部热负载 load={}".format("ON" if plant.load_active else "OFF"))
            elif cmd == "stuck" and len(parts) == 2:
                on = parts[1].lower() == "on"
                server.set_coil_stuck(on, False)
                print("继电器粘连故障 stuck={}".format("ON" if on else "OFF"))
            elif cmd == "freeze" and len(parts) == 2:
                plant.sensor_frozen = parts[1].lower() == "on"
                print("传感器冻结故障 freeze={}".format("ON" if plant.sensor_frozen else "OFF"))
            elif cmd == "speed" and len(parts) == 2:
                plant.speed = max(0.5, min(20.0, float(parts[1])))
                print("仿真倍速设为 {}x".format(plant.speed))
            else:
                print("无效命令，输入 help 查看支持命令。")
        except Exception as err:
            print("命令错误：{}".format(err))


def main():
    parser = argparse.ArgumentParser(description="Modbus RTU 从站与热过程仿真器")
    add_common_args(parser)
    parser.add_argument("--interactive", action="store_true", help="启用交互命令行")
    parser.add_argument("--plant", action="store_true", help="启用一阶热过程模型（SIL 闭环）")
    parser.add_argument("--speed", type=float, default=None, help="热模型倍速（如 5 表示 5 倍速）")
    parser.add_argument("--no-mqtt-sim", action="store_true", help="不连接 MQTT 场景注入桥接")
    args = parser.parse_args()

    cfg = load_merged_config(args.config, args.port, args.broker, args.mqtt_port)
    ctx, coil_block = build_context(cfg)
    serial_cfg = cfg["serial"]
    reg_cfg = cfg.get("registers", {})
    base_addr = reg_cfg.get("base_address", 0)
    init_vals = list(reg_cfg.get("initial_values", [235, 560, 1]))
    alarm_max = cfg.get("alarm", {}).get("value_max", 800)

    plant_cfg = dict(cfg.get("plant", {}))
    if args.speed is not None:
        plant_cfg["speed"] = args.speed

    server = ManagedModbusServer(ctx, cfg.get("modbus", {}).get("unit_id", 1), serial_cfg, coil_block)
    plant = PlantModel(server, base_addr, plant_cfg)
    sim_mqtt = None

    server.start()
    plant.start(enabled=bool(args.plant or plant_cfg.get("enabled", False)))
    if not args.no_mqtt_sim:
        sim_mqtt = attach_mqtt_sim_bridge(cfg, server, plant)

    print(
        "[modbus_sim] RTU 从站就绪：port={} baud={} plant={} speed={}x".format(
            serial_cfg["port"], serial_cfg["baudrate"], plant.enabled, plant.speed
        ),
        flush=True,
    )
    try:
        if args.interactive:
            run_interactive(server, plant, base_addr, init_vals, alarm_max)
        else:
            while True:
                time.sleep(1)
    except KeyboardInterrupt:
        pass
    finally:
        if sim_mqtt is not None:
            sim_mqtt.loop_stop()
            sim_mqtt.disconnect()
        plant.stop()
        server.stop()
        print("[modbus_sim] 已退出并释放串口 {}".format(serial_cfg["port"]), flush=True)


if __name__ == "__main__":
    main()
