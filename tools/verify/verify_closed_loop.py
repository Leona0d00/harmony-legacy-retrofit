#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Phase 1 执行驱动闭环自动验收脚本。

支持两种运行形态：
1. 物理硬件在环：连接真实 USB-RS485 串口（--port /dev/ttyACM0）验收 Hi3861 固件；
2. 零硬件 Linux 原生闭环（--with-posix-node）：自动用 socat 创建虚拟串口并拉起
   firmware/build-linux/retrofit_node，一条命令完整验收「感知 -> 决策 -> FC05 写线圈
   -> FC01 回读 -> 热模型降温 -> 迟滞释放 -> 继电器粘连 LOCKOUT」。
"""

import argparse
import json
from pathlib import Path
import shutil
import subprocess
import sys
import threading
import time

import paho.mqtt.client as mqtt

TOOLS_DIR = Path(__file__).resolve().parent.parent
PROJECT_ROOT = TOOLS_DIR.parent
MODBUS_SIM_DIR = TOOLS_DIR / "modbus_sim"
for p in (TOOLS_DIR, MODBUS_SIM_DIR):
    if str(p) not in sys.path:
        sys.path.insert(0, str(p))

from common_config import add_common_args, load_merged_config  # noqa: E402
from managed_server import ManagedModbusServer  # noqa: E402
from slave_rtu import PlantModel, build_context  # noqa: E402


class MqttProbe:
    """收集验收期间的 report / alarm / action 报文供断言检查。"""

    def __init__(self, broker, port, topics):
        self.topics = topics
        self.lock = threading.Lock()
        self.messages = []
        self.connected = threading.Event()
        self.client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id="verify_closed_loop")
        self.client.on_connect = self._on_connect
        self.client.on_message = self._on_message
        self.broker = broker
        self.port = int(port)

    def _on_connect(self, client, userdata, flags, reason_code, properties):
        if reason_code == 0:
            for t in self.topics:
                client.subscribe(t, qos=0)
            self.connected.set()

    def _on_message(self, client, userdata, msg):
        try:
            payload = json.loads(msg.payload.decode("utf-8"))
        except Exception:
            return
        with self.lock:
            self.messages.append((time.time(), msg.topic, payload))

    def start(self):
        self.client.connect(self.broker, self.port, keepalive=30)
        self.client.loop_start()
        if not self.connected.wait(5):
            raise RuntimeError("连接 MQTT Broker 超时: {}:{}".format(self.broker, self.port))

    def wait_for(self, predicate, timeout_s, desc):
        """等待满足 predicate(topic, payload) 的新报文，超时抛出 TimeoutError。"""
        deadline = time.time() + timeout_s
        start_ts = time.time()
        while time.time() < deadline:
            with self.lock:
                for ts, topic, payload in self.messages:
                    if ts >= start_ts - 0.5 and predicate(topic, payload):
                        return payload
            time.sleep(0.2)
        raise TimeoutError("等待超时（{}s）：{}".format(timeout_s, desc))

    def stop(self):
        self.client.loop_stop()
        self.client.disconnect()


def main():
    parser = argparse.ArgumentParser(description="执行驱动闭环自动验收")
    add_common_args(parser)
    parser.add_argument("--speed", type=float, default=8.0, help="热模型倍速（默认 8x）")
    parser.add_argument("--timeout", type=float, default=30.0, help="单阶段超时秒数（默认 30s）")
    parser.add_argument(
        "--with-posix-node",
        action="store_true",
        help="自动用 socat + Linux 原生固件 retrofit_node 执行零硬件端到端闭环验收",
    )
    args = parser.parse_args()

    cfg = load_merged_config(args.config, args.port, args.broker, args.mqtt_port)
    mqtt_cfg = cfg["mqtt"]
    broker = mqtt_cfg.get("broker", "127.0.0.1")
    mport = int(mqtt_cfg.get("port", 1883))
    report_t = mqtt_cfg.get("topic", "iot/dev01/report")
    alarm_t = mqtt_cfg.get("alarm_topic", "iot/dev01/alarm")
    action_t = mqtt_cfg.get("action_topic", "iot/dev01/action")

    procs = []
    if args.with_posix_node:
        node_bin = PROJECT_ROOT / "firmware" / "build-linux" / "retrofit_node"
        if not node_bin.exists():
            raise SystemExit("未找到 Linux 原生固件 {}，请先执行: make -C firmware".format(node_bin))
        if shutil.which("socat") is None:
            raise SystemExit("未找到 socat，请先执行: sudo apt install -y socat")
        v0, v1 = "/tmp/retrofit_verify_v0", "/tmp/retrofit_verify_v1"
        socat_p = subprocess.Popen(
            ["socat", "pty,raw,echo=0,link=" + v0, "pty,raw,echo=0,link=" + v1],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        procs.append(socat_p)
        for _ in range(30):
            if Path(v0).exists() and Path(v1).exists():
                break
            time.sleep(0.1)
        cfg["serial"]["port"] = v0

    ctx, coil_block = build_context(cfg)
    server = ManagedModbusServer(ctx, cfg.get("modbus", {}).get("unit_id", 1), cfg["serial"], coil_block)
    plant_cfg = dict(cfg.get("plant", {}))
    plant_cfg["speed"] = args.speed
    plant_cfg["noise_std"] = 0.0
    plant = PlantModel(server, cfg.get("registers", {}).get("base_address", 0), plant_cfg)
    probe = MqttProbe(broker, mport, [report_t, alarm_t, action_t])

    try:
        probe.start()
        server.start()
        plant.start(enabled=True)

        if args.with_posix_node:
            node_p = subprocess.Popen(
                [
                    str(PROJECT_ROOT / "firmware" / "build-linux" / "retrofit_node"),
                    "--port", "/tmp/retrofit_verify_v1",
                    "--broker", broker,
                    "--mqtt-port", str(mport),
                    "--poll-ms", "500",
                    "--control-enable",
                ],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            procs.append(node_p)

        # 阶段 1：正常三点位采集
        t0 = time.time()
        probe.wait_for(lambda t, p: t == report_t and p.get("point") == "温度", args.timeout, "正常温度点位上报")
        print("[PASS 1/5] 正常采集上报通过 ({:.1f}s)".format(time.time() - t0), flush=True)

        # 阶段 2：升温越限 -> 自动开启冷却线圈并回读确认
        t1 = time.time()
        plant.inject_temp(79.0)
        plant.set_load(True)
        probe.wait_for(lambda t, p: t == alarm_t and p.get("alarm") == 1, args.timeout, "温度越限告警")
        ev_on = probe.wait_for(
            lambda t, p: t == action_t and p.get("action") == "on" and p.get("ok") == 1,
            args.timeout,
            "执行器自动开启回执 action(on, ok=1)",
        )
        assert server.get_coils(0, 1)[0] is True, "线圈 0x0000 未置 1"
        print("[PASS 2/5] 越限自动驱动冷却 ON 通过 ({:.1f}s) -> {}".format(time.time() - t1, ev_on["reason"]), flush=True)

        # 阶段 3：热模型降温至 <=75℃ -> 迟滞自动关闭冷却线圈
        t2 = time.time()
        ev_off = probe.wait_for(
            lambda t, p: t == action_t and p.get("action") == "off" and p.get("ok") == 1,
            args.timeout,
            "温度回落至回差线后关闭执行器 action(off, ok=1)",
        )
        assert server.get_coils(0, 1)[0] is False, "线圈 0x0000 未关断"
        print("[PASS 3/5] 20℃回差降温关断 OFF（<=60℃）通过 ({:.1f}s) -> {}".format(time.time() - t2, ev_off["reason"]), flush=True)

        # 阶段 4：继电器粘连故障注入 -> 回读不一致重试后进入 LOCKOUT
        t3 = time.time()
        server.set_coil_stuck(True, False)
        plant.inject_temp(84.0)
        plant.set_load(True)
        ev_lock = probe.wait_for(
            lambda t, p: t == action_t and p.get("ok") == 0 and p.get("state") == "LOCKOUT",
            args.timeout,
            "继电器粘连触发 LOCKOUT 保护事件",
        )
        print("[PASS 4/5] 继电器粘连故障保护 LOCKOUT 通过 ({:.1f}s) -> {}".format(time.time() - t3, ev_lock["reason"]), flush=True)

        # 阶段 5：解除锁定并切换至比例调速模式（prop），验证功率按超温差值连续调节
        t4 = time.time()
        cmd_t = mqtt_cfg.get("cmd_topic", "iot/dev01/cmd")
        server.set_coil_stuck(False, False)
        probe.client.publish(cmd_t, json.dumps({"cmd": "reset_lockout"}))
        probe.client.publish(cmd_t, json.dumps({"cmd": "mode", "value": "prop"}))
        plant.inject_temp(77.5)
        plant.set_load(True)
        ev_prop = probe.wait_for(
            lambda t, p: t == action_t and p.get("action") == "power" and p.get("ok") == 1 and 10 <= int(p.get("power", 0)) <= 90,
            args.timeout,
            "比例调速模式输出中间功率 action(power, ok=1)",
        )
        print("[PASS 5/5] 比例调速模式（prop）连续功率控制通过 ({:.1f}s) -> power={}%".format(time.time() - t4, ev_prop.get("power")), flush=True)
        print("[ALL PASS] 感知 -> 两位式20℃回差 -> 故障锁定 -> 比例调速恒温全闭环验收通过！", flush=True)
    finally:
        for p in reversed(procs):
            p.terminate()
            try:
                p.wait(timeout=3)
            except Exception:
                p.kill()
        plant.stop()
        server.stop()
        probe.stop()


if __name__ == "__main__":
    main()
