#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""本地 Web 运维看板后端（4-Tab 工作台 + SSE + MQTT + 串口 AT 桥接 + JSONL 审计录制）。

用法：
  python tools/ops/web_dashboard.py --host 0.0.0.0 --web-port 8080
  python tools/ops/web_dashboard.py --host 0.0.0.0 --web-port 8080 --at-port /dev/ttyUSB0
  python tools/ops/web_dashboard.py --replay logs/ops_xxxx.jsonl
"""

import argparse
from collections import deque
from datetime import datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import queue
import socket
import sys
import threading
import time

import paho.mqtt.client as mqtt

TOOLS_DIR = Path(__file__).resolve().parent.parent
PROJECT_ROOT = TOOLS_DIR.parent
OPS_DIR = Path(__file__).resolve().parent
WEB_DIR = OPS_DIR / "web"
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))
if str(OPS_DIR) not in sys.path:
    sys.path.insert(0, str(OPS_DIR))

from common_config import add_common_args, load_merged_config  # noqa: E402
from at_shell import is_noise_line  # noqa: E402

try:
    import serial
    from serial.tools import list_ports as serial_list_ports
except ImportError:
    serial = None
    serial_list_ports = None

DISCOVER_PROBE_MSG = b"RETROFIT_DISCOVER?"
DISCOVER_REPLY_FMT = "RETROFIT_BROKER:{}"


def list_available_ports():
    """枚举本机可用串口列表，供网页端下拉选择。"""
    if serial_list_ports is None:
        return []
    result = []
    try:
        for p in serial_list_ports.comports():
            result.append({
                "device": p.device,
                "description": p.description or p.device,
            })
    except Exception:
        return []
    return result


def detect_local_ipv4():
    """探测本机面向局域网的默认出站 IPv4 地址（探测失败回退 127.0.0.1）。"""
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.connect(("8.8.8.8", 80))
        return sock.getsockname()[0]
    except Exception:
        return "127.0.0.1"
    finally:
        sock.close()


def translate_cmd_to_at(data):
    """将统一看板下行 JSON 命令转译为板端 AT Shell 指令。

    Args:
        data: 下行控制字典（cmd / value）。

    Returns:
        对应的 AT 命令字符串；不支持的命令返回 None。
    """
    cmd = str(data.get("cmd", "")).strip().lower()
    val = data.get("value")
    if cmd == "mode" and val:
        return "AT+MODE={}".format(str(val).strip().lower())
    if cmd == "source" and val:
        return "AT+SRC={}".format(str(val).strip().lower())
    if cmd == "reset_lockout":
        return "AT+MODE=reset"
    if cmd == "power" and val is not None:
        pct = max(0, min(100, int(val)))
        return "AT+PWR={}".format(pct)
    if cmd == "actuator" and val is not None:
        return "AT+PWR=100" if int(val) else "AT+PWR=0"
    return None


def parse_net_reply(lines):
    """从 AT+NET 应答行中解析板卡当前 Wi-Fi 与 Broker 配置摘要。"""
    info = {"ssid": "", "psk": "", "broker": "", "port": 1883, "src": "unknown"}
    for line in lines or []:
        text = line.strip()
        if text.startswith("+NET:"):
            body = text[5:]
            for part in body.split(","):
                if "=" not in part:
                    continue
                k, v = part.split("=", 1)
                k = k.strip()
                v = v.strip()
                if k == "broker":
                    if ":" in v:
                        ip_part, port_part = v.rsplit(":", 1)
                        info["broker"] = ip_part
                        try:
                            info["port"] = int(port_part)
                        except ValueError:
                            info["port"] = 1883
                    else:
                        info["broker"] = v
                elif k in ("ssid", "psk", "src"):
                    info[k] = v
            return info
    return info


def start_udp_discovery_responder(mqtt_port, discover_port=18830):
    """启动局域网 UDP Broker 自动发现应答线程（监听 RETROFIT_DISCOVER?）。"""
    if not discover_port or int(discover_port) <= 0:
        return None
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        sock.bind(("0.0.0.0", int(discover_port)))
        sock.settimeout(1.0)
    except Exception as exc:
        sock.close()
        print("[web_dashboard] UDP 自动发现监听失败 ({}): {}".format(discover_port, exc), flush=True)
        return None

    stop_ev = threading.Event()
    reply_bytes = DISCOVER_REPLY_FMT.format(int(mqtt_port)).encode("ascii")

    def worker():
        while not stop_ev.is_set():
            try:
                data, addr = sock.recvfrom(256)
            except socket.timeout:
                continue
            except OSError:
                break
            if data.strip() == DISCOVER_PROBE_MSG:
                try:
                    sock.sendto(reply_bytes, addr)
                except OSError:
                    pass
        try:
            sock.close()
        except OSError:
            pass

    t = threading.Thread(target=worker, name="udp-discover", daemon=True)
    t.start()
    return (stop_ev, sock)


class AtSerialBridge:
    """全双工单读线程串口桥：同时承载 @TELEM 遥测流与 AT Shell 请求-响应。"""

    def __init__(self, port=None, baud=115200, on_telem=None):
        self.port = port or ""
        self.baud = int(baud)
        self.ser = None
        self._on_telem = on_telem
        self._state_lock = threading.Lock()
        self._cmd_lock = threading.Lock()
        self._stop_event = threading.Event()
        self._reader_thread = None
        self._cmd_ctx = None
        if self.port:
            self.connect(self.port)

    def set_telem_handler(self, on_telem):
        """注册 @TELEM 遥测帧回调函数。"""
        with self._state_lock:
            self._on_telem = on_telem

    def _stop_reader_locked(self):
        """停止后台读线程并关闭串口（调用方须已持有 _state_lock）。"""
        self._stop_event.set()
        ser = self.ser
        self.ser = None
        t = self._reader_thread
        self._reader_thread = None
        if ser is not None:
            try:
                ser.close()
            except Exception:
                pass
        return t

    def _reader_loop(self, ser):
        """单一后台读线程：分流 @TELEM 遥测帧与在途 AT 命令响应。"""
        raw_buf = b""
        while not self._stop_event.is_set():
            try:
                chunk = ser.read(512)
            except Exception:
                break
            if not chunk:
                continue
            raw_buf += chunk
            while b"\n" in raw_buf:
                raw_line, raw_buf = raw_buf.split(b"\n", 1)
                text = raw_line.decode("utf-8", errors="replace").strip("\r\n")
                if not text:
                    continue
                self._dispatch_line(text)

    def _dispatch_line(self, text):
        """按前缀分类单行串口输出并分发至遥测回调或 AT 等待队列。"""
        stripped = text.strip()
        if stripped.startswith("@TELEM:"):
            body = stripped[7:]
            if "|" in body:
                topic, payload_str = body.split("|", 1)
                try:
                    payload = json.loads(payload_str)
                except Exception:
                    payload = None
                cb = None
                with self._state_lock:
                    cb = self._on_telem
                if cb is not None and payload is not None:
                    try:
                        cb(topic.strip(), payload)
                    except Exception:
                        pass
            with self._state_lock:
                ctx = self._cmd_ctx
                if ctx is not None and ctx["raw"]:
                    ctx["lines"].append(text)
            return

        with self._state_lock:
            ctx = self._cmd_ctx
            if ctx is None:
                return
            if stripped == ctx["cmd"]:
                return
            if ctx["raw"] or not is_noise_line(text):
                ctx["lines"].append(text)
            if stripped == "OK" or stripped.startswith("ERROR"):
                ctx["event"].set()

    def connect(self, port=None, baud=None):
        """打开目标串口并启动后台全双工读取线程。"""
        old_thread = None
        with self._state_lock:
            target_port = (port if port is not None else self.port).strip()
            target_baud = int(baud) if baud is not None else self.baud
            if serial is None:
                return {"ok": False, "connected": False, "port": target_port,
                        "error": "未安装 pyserial"}
            if not target_port:
                return {"ok": False, "connected": False, "port": "",
                        "error": "请先填写串口号（如 /dev/ttyUSB0 或 COM8）"}
            old_thread = self._stop_reader_locked()

        if old_thread is not None and old_thread.is_alive():
            old_thread.join(timeout=0.5)

        try:
            ser = serial.Serial(
                target_port, target_baud, timeout=0.1,
                dsrdtr=False, rtscts=False,
            )
        except Exception as exc:
            with self._state_lock:
                self.port = target_port
            return {"ok": False, "connected": False, "port": target_port,
                    "error": str(exc)}

        with self._state_lock:
            self.ser = ser
            self.port = target_port
            self.baud = target_baud
            self._stop_event.clear()
            t = threading.Thread(target=self._reader_loop, args=(ser,),
                                 name="serial-reader", daemon=True)
            self._reader_thread = t
            t.start()
            return {"ok": True, "connected": True, "port": self.port, "error": None}

    def disconnect(self):
        """停止读线程并释放串口占用，便于切换回 hiburn.py 烧录固件。"""
        with self._state_lock:
            old_thread = self._stop_reader_locked()
            port = self.port
        if old_thread is not None and old_thread.is_alive():
            old_thread.join(timeout=0.5)
        return {"ok": True, "connected": False, "port": port, "error": None}

    def status(self):
        """返回当前串口连接状态快照。"""
        with self._state_lock:
            connected = self.ser is not None and bool(getattr(self.ser, "is_open", False))
            return {"connected": connected, "port": self.port, "baud": self.baud}

    def execute(self, cmd, show_raw=False, timeout_s=1.8):
        """通过已连接串口发送一条 AT 命令并等待过滤后的完整响应。"""
        cmd_clean = (cmd or "").strip()
        if not cmd_clean:
            st = self.status()
            return {"ok": False, "lines": [], "connected": st["connected"],
                    "port": st["port"], "error": "命令为空"}

        with self._cmd_lock:
            with self._state_lock:
                ser = self.ser
                if ser is None or not getattr(ser, "is_open", False):
                    return {"ok": False, "lines": [], "connected": False,
                            "port": self.port, "error": "串口未连接，请先连接串口"}
                ctx = {
                    "cmd": cmd_clean,
                    "raw": bool(show_raw),
                    "lines": [],
                    "event": threading.Event(),
                }
                self._cmd_ctx = ctx

            try:
                ser.write((cmd_clean + "\r\n").encode("ascii", errors="ignore"))
                ser.flush()
                ctx["event"].wait(timeout=timeout_s)
            except Exception as exc:
                with self._state_lock:
                    self._cmd_ctx = None
                self.disconnect()
                return {"ok": False, "lines": [], "connected": False,
                        "port": self.port, "error": "串口通信异常: {}".format(exc)}

            with self._state_lock:
                self._cmd_ctx = None
                lines = list(ctx["lines"])
                port = self.port
                connected = self.ser is not None and bool(getattr(self.ser, "is_open", False))
            return {"ok": True, "lines": lines, "connected": connected,
                    "port": port, "error": None}


class DashboardStore:
    """维护看板实时状态、600 点双轨历史、环境告警沿检测、审计流与 SSE 队列。"""

    def __init__(self, cfg, record_path=None, at_bridge=None, link_mode="auto"):
        self.cfg = cfg
        self.at_bridge = at_bridge
        self.lock = threading.Lock()
        self.history = deque(maxlen=600)
        self.events = deque(maxlen=120)
        self.subscribers = set()
        self.record_file = None
        if record_path is not None:
            record_path.parent.mkdir(parents=True, exist_ok=True)
            self.record_file = record_path.open("a", encoding="utf-8")

        alarm_cfg = cfg.get("alarm", {})
        self.state = {
            "link_mode": link_mode if link_mode in ("auto", "mqtt", "serial") else "auto",
            "active_link": "offline",
            "mqtt_connected": False,
            "broker": "{}:{}".format(
                cfg["mqtt"].get("broker", "127.0.0.1"),
                cfg["mqtt"].get("port", 1883),
            ),
            "device": "等待设备上线",
            "ip": "--",
            "online": False,
            "last_seen": 0.0,
            "uptime": 0,
            "mode": "readonly",
            "ctrl_state": "IDLE",
            "coil_on": 0,
            "power_pct": 0,
            "source_policy": "thermistor",
            "active_source": "thermistor",
            "actuator_bypassed": False,
            "points": {
                "温度": None,
                "湿度": None,
                "状态": None,
                "therm_adc": None,
                "therm_mv": None,
                "light_do": None,
                "rain_do": None,
                "sound_do": None,
                "touch_do": None,
            },
            "env_alarms": {
                "light": False,
                "rain": False,
                "sound": False,
                "touch": False,
            },
            "alarm_active": False,
            "alarm_max": alarm_cfg.get("value_max", 800) / 10.0,
            "hysteresis_off": alarm_cfg.get("hysteresis_off", 600) / 10.0,
            "setpoint": alarm_cfg.get("setpoint", 700) / 10.0,
            "prop_band": alarm_cfg.get("prop_band", 150) / 10.0,
            "metrics": {
                "action_count": 0,
                "last_recovery_s": None,
                "undershoot_c": None,
                "last_action_reason": "--",
                "last_readback_ok": None,
            },
        }
        self._alarm_start_ts = None
        self._cooling_min_t = None

    def close(self):
        """关闭 JSONL 审计日志文件。"""
        if self.record_file is not None:
            self.record_file.close()
            self.record_file = None

    def set_connected(self, connected):
        """更新 MQTT 连接状态，并在 auto 模式下按需切换板端串口遥测镜像。"""
        with self.lock:
            self.state["mqtt_connected"] = bool(connected)
            mode = self.state["link_mode"]
        if mode == "auto" and self.at_bridge is not None and self.at_bridge.status()["connected"]:
            target_cmd = "AT+TELEM=0" if connected else "AT+TELEM=1"
            threading.Thread(
                target=self.at_bridge.execute, args=(target_cmd,),
                daemon=True,
            ).start()
        self._broadcast("state", self.snapshot())

    def set_link_mode(self, mode):
        """切换连接模式（auto / mqtt / serial）并广播最新状态。"""
        if mode not in ("auto", "mqtt", "serial"):
            return
        with self.lock:
            self.state["link_mode"] = mode
        self._broadcast("state", self.snapshot())

    def compute_active_link(self):
        """根据 link_mode 与底层连接状态计算当前生效的数据/控制通道。"""
        serial_ok = bool(self.at_bridge and self.at_bridge.status()["connected"])
        with self.lock:
            mode = self.state["link_mode"]
            mqtt_ok = bool(self.state["mqtt_connected"])
        if mode == "serial":
            return "serial" if serial_ok else "offline"
        if mode == "mqtt":
            return "mqtt" if mqtt_ok else "offline"
        if mqtt_ok:
            return "mqtt"
        if serial_ok:
            return "serial"
        return "offline"

    def handle_serial_telem(self, topic, payload):
        """接收串口 @TELEM 遥测帧，按当前连接策略送入统一看板状态机。"""
        with self.lock:
            mode = self.state["link_mode"]
            mqtt_ok = bool(self.state["mqtt_connected"])
        if mode == "serial" or (mode == "auto" and not mqtt_ok):
            self.ingest_mqtt(topic, payload)

    def notify_changed(self):
        """在外部状态（如串口桥接连接状态）变化后广播最新快照。"""
        self._broadcast("state", self.snapshot())

    def _record_env_edge(self, pname, prev_val, new_val, now):
        """根据 4 路数字传感器跳变更新 env_alarms 并写入沿触发审计事件。"""
        ts_str = datetime.fromtimestamp(now).strftime("%H:%M:%S")
        env = self.state["env_alarms"]
        if pname == "light_do":
            active = (new_val == 0)
            env["light"] = active
            if active and prev_val != 0:
                self.events.appendleft({
                    "ts": ts_str, "kind": "env",
                    "text": "机柜门开启/强光告警（光敏传感器 IO10 触发）", "ok": False,
                })
        elif pname == "rain_do":
            active = (new_val == 0)
            env["rain"] = active
            if active and prev_val != 0:
                self.events.appendleft({
                    "ts": ts_str, "kind": "env",
                    "text": "浸水/漏液告警（雨滴传感器 IO13 触发）", "ok": False,
                })
        elif pname == "sound_do":
            active = (new_val == 0)
            env["sound"] = active
            if active and prev_val != 0:
                self.events.appendleft({
                    "ts": ts_str, "kind": "env",
                    "text": "设备异响告警（声音传感器 IO9 触发）", "ok": False,
                })
        elif pname == "touch_do":
            active = (new_val == 1)
            env["touch"] = active
            if active and prev_val != 1:
                self.events.appendleft({
                    "ts": ts_str, "kind": "touch",
                    "text": "现场人工巡检确认（触摸传感器 IO7 触发）", "ok": True,
                })

    def ingest_mqtt(self, topic, payload_dict, ts=None):
        """处理一条 MQTT 报文并更新状态、双轨时间序列与控制指标。"""
        now = ts if ts is not None else time.time()
        with self.lock:
            if self.record_file is not None:
                rec = {"ts": now, "topic": topic, "payload": payload_dict}
                self.record_file.write(json.dumps(rec, ensure_ascii=False) + "\n")
                self.record_file.flush()

            dev = payload_dict.get("device")
            if dev:
                self.state["device"] = dev
                self.state["last_seen"] = now
            if "ip" in payload_dict:
                self.state["ip"] = payload_dict["ip"]
            if "uptime" in payload_dict:
                self.state["uptime"] = payload_dict["uptime"]
            if "mode" in payload_dict:
                self.state["mode"] = payload_dict["mode"]
            if "state" in payload_dict:
                self.state["ctrl_state"] = payload_dict["state"]
            if "coil" in payload_dict:
                self.state["coil_on"] = int(payload_dict["coil"])
            if "power" in payload_dict:
                self.state["power_pct"] = int(payload_dict["power"])
            if "source_policy" in payload_dict:
                self.state["source_policy"] = payload_dict["source_policy"]
            if "active_source" in payload_dict:
                self.state["active_source"] = payload_dict["active_source"]
            if "actuator_bypassed" in payload_dict:
                self.state["actuator_bypassed"] = bool(payload_dict["actuator_bypassed"])
            if "source" in payload_dict:
                self.state["active_source"] = payload_dict["source"]

            if "point" in payload_dict:
                pname = payload_dict["point"]
                raw = payload_dict.get("raw", 0)
                scale = payload_dict.get("scale", 1) or 1
                val = round(raw / scale, 1) if scale > 1 else raw
                prev_val = self.state["points"].get(pname)
                self.state["points"][pname] = val
                if pname in ("light_do", "rain_do", "sound_do", "touch_do"):
                    self._record_env_edge(pname, prev_val, int(val), now)
                if pname == "温度":
                    alarm_flag = bool(payload_dict.get("alarm", 0))
                    self.state["alarm_active"] = alarm_flag
                    self.history.append({
                        "ts": round(now, 2),
                        "temp": val,
                        "coil": self.state["coil_on"],
                        "power": self.state["power_pct"],
                        "alarm": int(alarm_flag),
                    })
                    off_line = 26.0 if self.state["active_source"] == "thermistor" else self.state["hysteresis_off"]
                    if alarm_flag and self._alarm_start_ts is None:
                        self._alarm_start_ts = now
                    if self.state["coil_on"]:
                        if self._cooling_min_t is None or val < self._cooling_min_t:
                            self._cooling_min_t = val
                    if not alarm_flag and self._alarm_start_ts is not None and val <= off_line:
                        self.state["metrics"]["last_recovery_s"] = round(now - self._alarm_start_ts, 1)
                        self._alarm_start_ts = None

            elif "actuator" in payload_dict:
                self.state["metrics"]["action_count"] += 1
                self.state["metrics"]["last_action_reason"] = payload_dict.get("reason", "--")
                self.state["metrics"]["last_readback_ok"] = bool(payload_dict.get("ok", 0))
                if payload_dict.get("ok"):
                    if "power" in payload_dict:
                        self.state["power_pct"] = int(payload_dict["power"])
                        self.state["coil_on"] = 1 if self.state["power_pct"] > 0 else 0
                    else:
                        self.state["coil_on"] = 1 if payload_dict.get("action") == "on" else 0
                        self.state["power_pct"] = 100 if self.state["coil_on"] else 0
                    off_line = 26.0 if self.state["active_source"] == "thermistor" else self.state["hysteresis_off"]
                    if self.state["coil_on"] == 0 and self._cooling_min_t is not None:
                        diff = round(max(0.0, off_line - self._cooling_min_t), 2)
                        self.state["metrics"]["undershoot_c"] = diff
                        self._cooling_min_t = None
                self.events.appendleft({
                    "ts": datetime.fromtimestamp(now).strftime("%H:%M:%S"),
                    "kind": "action",
                    "text": "{} {} ({} -> {}, pwr={}%) [{} / {}]".format(
                        payload_dict.get("actuator"),
                        payload_dict.get("action", "").upper(),
                        payload_dict.get("before"),
                        payload_dict.get("after"),
                        self.state["power_pct"],
                        "OK" if payload_dict.get("ok") else "FAIL",
                        payload_dict.get("reason"),
                    ),
                    "ok": bool(payload_dict.get("ok", 0)),
                })
            elif payload_dict.get("boot"):
                self.events.appendleft({
                    "ts": datetime.fromtimestamp(now).strftime("%H:%M:%S"),
                    "kind": "boot",
                    "text": "节点上线 ({}) mode={} src={}".format(
                        payload_dict.get("ip", "--"),
                        self.state["mode"],
                        self.state["active_source"],
                    ),
                    "ok": True,
                })

            if payload_dict.get("alarm"):
                self.events.appendleft({
                    "ts": datetime.fromtimestamp(now).strftime("%H:%M:%S"),
                    "kind": "alarm",
                    "text": "温度越限告警: {:.1f}℃".format(self.state["points"].get("温度") or 0.0),
                    "ok": False,
                })

        self._broadcast("state", self.snapshot())

    def snapshot(self):
        """返回可供前端渲染的完整 JSON 快照。"""
        at_st = (self.at_bridge.status()
                 if self.at_bridge
                 else {"connected": False, "port": "", "baud": 115200})
        with self.lock:
            now = time.time()
            st = dict(self.state)
            st["points"] = dict(self.state["points"])
            st["env_alarms"] = dict(self.state["env_alarms"])
            st["metrics"] = dict(self.state["metrics"])
            st["online"] = st["last_seen"] > 0 and (now - st["last_seen"] < 60.0)
            st["since_seen_s"] = round(now - st["last_seen"], 1) if st["last_seen"] > 0 else None
            st["at_serial"] = at_st
            mode = st["link_mode"]
            if mode == "serial":
                st["active_link"] = "serial" if at_st["connected"] else "offline"
            elif mode == "mqtt":
                st["active_link"] = "mqtt" if st["mqtt_connected"] else "offline"
            else:
                st["active_link"] = ("mqtt" if st["mqtt_connected"]
                                     else ("serial" if at_st["connected"] else "offline"))
            return {
                "state": st,
                "history": list(self.history),
                "events": list(self.events),
            }

    def subscribe(self):
        """注册一个新的 SSE 客户端队列。"""
        q = queue.Queue(maxsize=32)
        with self.lock:
            self.subscribers.add(q)
        return q

    def unsubscribe(self, q):
        """移除已断开的 SSE 客户端队列。"""
        with self.lock:
            self.subscribers.discard(q)

    def _broadcast(self, event_name, data):
        msg = "event: {}\ndata: {}\n\n".format(event_name, json.dumps(data, ensure_ascii=False))
        with self.lock:
            dead = []
            for q in self.subscribers:
                try:
                    q.put_nowait(msg)
                except queue.Full:
                    dead.append(q)
            for q in dead:
                self.subscribers.discard(q)


def make_handler(store, mqtt_client, cfg, at_bridge):
    """构造绑定状态仓库、MQTT 客户端与串口 AT 桥接器的 HTTP 处理器类。"""
    cmd_topic = cfg["mqtt"].get("cmd_topic", "iot/dev01/cmd")
    sim_topic = cfg["mqtt"].get("sim_topic", "iot/dev01/sim")

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, fmt, *args):
            return

        def _send_json(self, code, obj):
            body = json.dumps(obj, ensure_ascii=False).encode("utf-8")
            self.send_response(code)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self):
            if self.path in ("/", "/index.html"):
                html = (WEB_DIR / "index.html").read_bytes()
                self.send_response(200)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Length", str(len(html)))
                self.end_headers()
                self.wfile.write(html)
            elif self.path == "/api/state":
                self._send_json(200, store.snapshot())
            elif self.path == "/api/ports":
                self._send_json(200, {
                    "ports": list_available_ports(),
                    "local_ip": detect_local_ipv4(),
                })
            elif self.path == "/events":
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream; charset=utf-8")
                self.send_header("Cache-Control", "no-cache")
                self.send_header("Connection", "keep-alive")
                self.end_headers()
                q = store.subscribe()
                try:
                    init_msg = "event: state\ndata: {}\n\n".format(
                        json.dumps(store.snapshot(), ensure_ascii=False)
                    )
                    self.wfile.write(init_msg.encode("utf-8"))
                    self.wfile.flush()
                    while True:
                        try:
                            chunk = q.get(timeout=10)
                            self.wfile.write(chunk.encode("utf-8"))
                        except queue.Empty:
                            self.wfile.write(b": keepalive\n\n")
                        self.wfile.flush()
                except (BrokenPipeError, ConnectionResetError):
                    pass
                finally:
                    store.unsubscribe(q)
            else:
                self._send_json(404, {"error": "not found"})

        def do_POST(self):
            length = int(self.headers.get("Content-Length", "0") or "0")
            raw = self.rfile.read(length) if length > 0 else b"{}"
            try:
                data = json.loads(raw.decode("utf-8"))
            except Exception:
                self._send_json(400, {"error": "invalid json"})
                return

            if self.path == "/api/at":
                action = data.get("action", "send")
                if action == "connect":
                    res = at_bridge.connect(port=data.get("port"), baud=data.get("baud"))
                    if res["ok"] and store.compute_active_link() == "serial":
                        at_bridge.execute("AT+TELEM=1")
                    store.notify_changed()
                    self._send_json(200 if res["ok"] else 503, res)
                elif action == "disconnect":
                    if at_bridge.status()["connected"]:
                        at_bridge.execute("AT+TELEM=0", timeout_s=0.5)
                    res = at_bridge.disconnect()
                    store.notify_changed()
                    self._send_json(200, res)
                elif action == "send":
                    res = at_bridge.execute(data.get("cmd", ""), show_raw=bool(data.get("raw", False)))
                    self._send_json(200 if res["ok"] else 503, res)
                else:
                    self._send_json(400, {"ok": False, "error": "unknown action"})
                return

            if self.path == "/api/link":
                mode = str(data.get("mode", "")).strip().lower()
                if mode not in ("auto", "mqtt", "serial"):
                    self._send_json(400, {"ok": False, "error": "mode must be auto|mqtt|serial"})
                    return
                port = data.get("port")
                if mode == "serial":
                    if not at_bridge.status()["connected"] or (port and port.strip() and port.strip() != at_bridge.status()["port"]):
                        res = at_bridge.connect(port=port)
                        if not res["ok"]:
                            store.notify_changed()
                            self._send_json(503, {"ok": False, "error": res["error"], "mode": mode})
                            return
                    store.set_link_mode("serial")
                    at_bridge.execute("AT+TELEM=1")
                elif mode == "mqtt":
                    store.set_link_mode("mqtt")
                    if at_bridge.status()["connected"]:
                        at_bridge.execute("AT+TELEM=0", timeout_s=0.8)
                else:
                    store.set_link_mode("auto")
                    if at_bridge.status()["connected"]:
                        active = store.compute_active_link()
                        at_bridge.execute("AT+TELEM=1" if active == "serial" else "AT+TELEM=0",
                                          timeout_s=0.8)
                store.notify_changed()
                self._send_json(200, {
                    "ok": True,
                    "mode": mode,
                    "active_link": store.compute_active_link(),
                    "at_serial": at_bridge.status(),
                })
                return

            if self.path == "/api/netcfg":
                action = str(data.get("action", "read")).strip().lower()
                if not at_bridge.status()["connected"]:
                    self._send_json(503, {"ok": False, "error": "请先连接板端 USB 串口"})
                    return
                if action == "read":
                    res = at_bridge.execute("AT+NET")
                    info = parse_net_reply(res.get("lines", []))
                    self._send_json(200 if res["ok"] else 503, {
                        "ok": res["ok"], "config": info, "lines": res.get("lines", []),
                        "error": res.get("error"),
                    })
                    return
                if action == "reset":
                    lines = []
                    r1 = at_bridge.execute("AT+NETRST")
                    lines.extend(r1.get("lines", []))
                    if r1["ok"] and data.get("reboot", True):
                        r2 = at_bridge.execute("AT+REBOOT", timeout_s=0.8)
                        lines.extend(r2.get("lines", []))
                    self._send_json(200 if r1["ok"] else 503, {
                        "ok": r1["ok"], "lines": lines, "error": r1.get("error"),
                    })
                    return
                if action == "wifi_off":
                    lines = []
                    r1 = at_bridge.execute('AT+WIFI="off",""')
                    lines.extend(r1.get("lines", []))
                    if r1["ok"] and data.get("reboot", True):
                        r2 = at_bridge.execute("AT+REBOOT", timeout_s=0.8)
                        lines.extend(r2.get("lines", []))
                    self._send_json(200 if r1["ok"] else 503, {
                        "ok": r1["ok"], "lines": lines, "error": r1.get("error"),
                    })
                    return
                if action == "save":
                    ssid = str(data.get("ssid", "")).strip()
                    psk = str(data.get("psk", "")).strip()
                    broker = str(data.get("broker", "")).strip()
                    port_val = data.get("port", 1883)
                    if not ssid and not broker:
                        self._send_json(400, {"ok": False, "error": "请至少填写 Wi-Fi SSID 或 Broker IP"})
                        return
                    lines = []
                    if ssid:
                        wifi_cmd = 'AT+WIFI="{}","{}"'.format(ssid, psk)
                        r_wifi = at_bridge.execute(wifi_cmd)
                        lines.extend(r_wifi.get("lines", []))
                        if not r_wifi["ok"]:
                            self._send_json(503, {"ok": False, "lines": lines, "error": r_wifi.get("error")})
                            return
                    if broker:
                        try:
                            port_i = int(port_val) if port_val else 1883
                        except ValueError:
                            port_i = 1883
                        mqtt_cmd = 'AT+MQTT="{}",{}'.format(broker, port_i)
                        r_mqtt = at_bridge.execute(mqtt_cmd)
                        lines.extend(r_mqtt.get("lines", []))
                        if not r_mqtt["ok"]:
                            self._send_json(503, {"ok": False, "lines": lines, "error": r_mqtt.get("error")})
                            return
                    if data.get("reboot", True):
                        r_rb = at_bridge.execute("AT+REBOOT", timeout_s=0.8)
                        lines.extend(r_rb.get("lines", []))
                    self._send_json(200, {"ok": True, "lines": lines})
                    return
                self._send_json(400, {"ok": False, "error": "unknown netcfg action"})
                return

            if self.path == "/api/cmd":
                active = store.compute_active_link()
                if active == "serial":
                    at_cmd = translate_cmd_to_at(data)
                    if not at_cmd:
                        self._send_json(400, {"ok": False, "error": "串口模式暂不支持该命令"})
                        return
                    res = at_bridge.execute(at_cmd)
                    self._send_json(200 if res["ok"] else 503, {
                        "ok": res["ok"], "via": "serial", "cmd": at_cmd,
                        "lines": res.get("lines", []), "error": res.get("error"),
                    })
                    return
                if mqtt_client is None or active != "mqtt":
                    self._send_json(503, {"error": "当前无可用连接（MQTT 离线且未切入 USB 串口模式）"})
                    return
                mqtt_client.publish(cmd_topic, json.dumps(data, ensure_ascii=False))
                self._send_json(200, {"ok": True, "via": "mqtt", "topic": cmd_topic})
                return

            if self.path == "/api/sim":
                if mqtt_client is None or not store.snapshot()["state"]["mqtt_connected"]:
                    self._send_json(503, {"error": "RS485 SIL 故障注入需要连接 MQTT 与 slave_rtu.py"})
                    return
                mqtt_client.publish(sim_topic, json.dumps(data, ensure_ascii=False))
                self._send_json(200, {"ok": True, "topic": sim_topic})
            else:
                self._send_json(404, {"error": "not found"})

    return Handler


def start_replay(store, replay_path, speed=2.0):
    """在后台线程中按时间间隔回放历史 JSONL 审计文件。"""
    def worker():
        prev_ts = None
        with Path(replay_path).open("r", encoding="utf-8") as f:
            for line in f:
                line = line.strip()
                if not line:
                    continue
                rec = json.loads(line)
                ts = rec.get("ts", time.time())
                if prev_ts is not None:
                    dt = max(0.0, min(2.0, (ts - prev_ts) / max(0.2, speed)))
                    time.sleep(dt)
                prev_ts = ts
                store.ingest_mqtt(rec.get("topic", ""), rec.get("payload", {}), ts=time.time())

    threading.Thread(target=worker, name="replay-worker", daemon=True).start()


def main():
    """解析命令行参数并启动本地 Web 运维看板服务。"""
    parser = argparse.ArgumentParser(description="存量设备鸿蒙改造模组 - 本地 Web 运维看板（4-Tab 工作台）")
    add_common_args(parser)
    parser.add_argument("--host", default="0.0.0.0", help="Web 监听地址（默认 0.0.0.0）")
    parser.add_argument("--web-port", type=int, default=8080, help="Web 端口（默认 8080）")
    parser.add_argument("--at-port", default=None, help="可选：启动时自动连接的板端 AT Shell 串口（如 /dev/ttyUSB0）")
    parser.add_argument("--at-baud", type=int, default=115200, help="AT Shell 串口波特率（默认 115200）")
    parser.add_argument("--link-mode", choices=("auto", "mqtt", "serial"), default="auto",
                        help="看板连接模式：auto（MQTT 优先、串口兜底）/ mqtt / serial（免 Mosquitto）")
    parser.add_argument("--discover-port", type=int, default=18830,
                        help="局域网 UDP 自动发现应答端口（默认 18830；设 0 关闭）")
    parser.add_argument("--replay", default=None, help="回放历史 JSONL 日志文件（无需 Broker）")
    parser.add_argument("--no-record", action="store_true", help="关闭 JSONL 审计录制")
    args = parser.parse_args()

    cfg = load_merged_config(args.config, args.port, args.broker, args.mqtt_port)
    rec_path = None
    if not args.replay and not args.no_record:
        rec_path = PROJECT_ROOT / "logs" / "ops_{}.jsonl".format(datetime.now().strftime("%Y%m%d_%H%M%S"))

    at_bridge = AtSerialBridge(port=args.at_port, baud=args.at_baud)
    store = DashboardStore(cfg, record_path=rec_path, at_bridge=at_bridge, link_mode=args.link_mode)
    at_bridge.set_telem_handler(store.handle_serial_telem)
    mqtt_client = None
    udp_disc = None

    if args.replay:
        store.set_connected(True)
        start_replay(store, args.replay)
    else:
        if args.link_mode != "serial":
            mqtt_client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id="retrofit_web_dashboard")

            def on_connect(cli, userdata, flags, reason_code, properties):
                store.set_connected(reason_code == 0)
                cli.subscribe("iot/dev01/#", qos=0)

            def on_disconnect(cli, userdata, flags, reason_code, properties):
                store.set_connected(False)

            def on_message(cli, userdata, msg):
                try:
                    payload = json.loads(msg.payload.decode("utf-8"))
                except Exception:
                    return
                if store.snapshot()["state"]["link_mode"] != "serial":
                    store.ingest_mqtt(msg.topic, payload)

            mqtt_client.on_connect = on_connect
            mqtt_client.on_disconnect = on_disconnect
            mqtt_client.on_message = on_message
            mqtt_client.connect_async(cfg["mqtt"].get("broker", "127.0.0.1"), int(cfg["mqtt"].get("port", 1883)), keepalive=30)
            mqtt_client.loop_start()

        udp_disc = start_udp_discovery_responder(
            int(cfg["mqtt"].get("port", 1883)), args.discover_port
        )
        if at_bridge.status()["connected"] and args.link_mode == "serial":
            at_bridge.execute("AT+TELEM=1")

        def serial_telem_watchdog():
            """串口兜底看门狗：板子重启或刚结束 Wi-Fi 超时后自动续开 AT+TELEM=1。"""
            while True:
                time.sleep(5.0)
                if store.compute_active_link() != "serial":
                    continue
                snap_st = store.snapshot()["state"]
                since = snap_st.get("since_seen_s")
                if since is None or since > 6.0:
                    at_bridge.execute("AT+TELEM=1", timeout_s=0.8)

        threading.Thread(target=serial_telem_watchdog, name="serial-telem-wd", daemon=True).start()

    httpd = ThreadingHTTPServer((args.host, args.web_port), make_handler(store, mqtt_client, cfg, at_bridge))
    at_st = at_bridge.status()
    print(
        "[web_dashboard] 已启动: http://{}:{}  (Mode={}, Broker={}:{}, AT={}, UDP={})".format(
            "localhost" if args.host == "0.0.0.0" else args.host,
            args.web_port,
            args.link_mode,
            cfg["mqtt"].get("broker", "127.0.0.1"),
            cfg["mqtt"].get("port", 1883),
            "{}({})".format(at_st["port"], "已连接" if at_st["connected"] else "未连接") if at_st["port"] else "按需连接",
            args.discover_port if udp_disc else "off",
        ),
        flush=True,
    )
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        httpd.server_close()
        if udp_disc is not None:
            udp_disc[0].set()
        if mqtt_client is not None:
            mqtt_client.loop_stop()
            mqtt_client.disconnect()
        if at_bridge.status()["connected"]:
            at_bridge.execute("AT+TELEM=0", timeout_s=0.4)
        at_bridge.disconnect()
        store.close()


if __name__ == "__main__":
    main()
