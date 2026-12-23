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
from at_shell import send_and_read  # noqa: E402

try:
    import serial
except ImportError:
    serial = None


class AtSerialBridge:
    """线程安全的串口 AT Shell 桥接器，支持网页端按需连接、发令与释放串口。"""

    def __init__(self, port=None, baud=115200):
        self.port = port or ""
        self.baud = int(baud)
        self.ser = None
        self.lock = threading.Lock()
        if self.port:
            self.connect(self.port)

    def connect(self, port=None, baud=None):
        """打开目标串口并建立连接。

        Args:
            port: 可选的新串口路径（如 /dev/ttyUSB0 或 COM12）。
            baud: 可选的新波特率。

        Returns:
            包含 ok、connected、port 与 error 的状态字典。
        """
        with self.lock:
            target_port = (port if port is not None else self.port).strip()
            target_baud = int(baud) if baud is not None else self.baud
            if serial is None:
                return {"ok": False, "connected": False, "port": target_port,
                        "error": "未安装 pyserial"}
            if not target_port:
                return {"ok": False, "connected": False, "port": "",
                        "error": "请先填写串口号（如 /dev/ttyUSB0 或 COM12）"}
            if self.ser is not None:
                try:
                    self.ser.close()
                except Exception:
                    pass
                self.ser = None
            try:
                self.ser = serial.Serial(
                    target_port, target_baud, timeout=0.15,
                    dsrdtr=False, rtscts=False,
                )
                self.port = target_port
                self.baud = target_baud
                return {"ok": True, "connected": True, "port": self.port, "error": None}
            except Exception as exc:
                self.port = target_port
                self.ser = None
                return {"ok": False, "connected": False, "port": target_port,
                        "error": str(exc)}

    def disconnect(self):
        """关闭串口并释放设备占用，便于切换回 hiburn.py 烧录固件。"""
        with self.lock:
            if self.ser is not None:
                try:
                    self.ser.close()
                except Exception:
                    pass
                self.ser = None
            return {"ok": True, "connected": False, "port": self.port, "error": None}

    def status(self):
        """返回当前串口连接状态快照。"""
        with self.lock:
            connected = self.ser is not None and bool(getattr(self.ser, "is_open", False))
            return {"connected": connected, "port": self.port, "baud": self.baud}

    def execute(self, cmd, show_raw=False):
        """通过已连接串口发送一条 AT 命令并复用 at_shell 过滤规则返回响应。

        Args:
            cmd: AT 命令字符串（不含 CRLF）。
            show_raw: 为 True 时保留后台 pubTopic 等原始输出。

        Returns:
            包含 ok、lines、connected、port 与 error 的结果字典。
        """
        cmd_clean = (cmd or "").strip()
        if not cmd_clean:
            st = self.status()
            return {"ok": False, "lines": [], "connected": st["connected"],
                    "port": st["port"], "error": "命令为空"}
        with self.lock:
            if self.ser is None or not getattr(self.ser, "is_open", False):
                return {"ok": False, "lines": [], "connected": False,
                        "port": self.port, "error": "串口未连接，请先点击「连接串口」"}
            try:
                lines = send_and_read(self.ser, cmd_clean, timeout_s=1.5, show_raw=show_raw)
                return {"ok": True, "lines": lines, "connected": True,
                        "port": self.port, "error": None}
            except Exception as exc:
                try:
                    self.ser.close()
                except Exception:
                    pass
                self.ser = None
                return {"ok": False, "lines": [], "connected": False,
                        "port": self.port, "error": "串口通信异常: {}".format(exc)}


class DashboardStore:
    """维护看板实时状态、600 点双轨历史、环境告警沿检测、审计流与 SSE 队列。"""

    def __init__(self, cfg, record_path=None, at_bridge=None):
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
            "source_policy": "auto",
            "active_source": "rs485",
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
        """更新 MQTT 连接状态并向所有 SSE 客户端广播。"""
        with self.lock:
            self.state["mqtt_connected"] = bool(connected)
        self._broadcast("state", self.snapshot())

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
        with self.lock:
            now = time.time()
            st = dict(self.state)
            st["points"] = dict(self.state["points"])
            st["env_alarms"] = dict(self.state["env_alarms"])
            st["metrics"] = dict(self.state["metrics"])
            st["online"] = st["last_seen"] > 0 and (now - st["last_seen"] < 60.0)
            st["since_seen_s"] = round(now - st["last_seen"], 1) if st["last_seen"] > 0 else None
            st["at_serial"] = self.at_bridge.status() if self.at_bridge else {"connected": False, "port": "", "baud": 115200}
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
                    store.notify_changed()
                    self._send_json(200 if res["ok"] else 503, res)
                elif action == "disconnect":
                    res = at_bridge.disconnect()
                    store.notify_changed()
                    self._send_json(200, res)
                elif action == "send":
                    res = at_bridge.execute(data.get("cmd", ""), show_raw=bool(data.get("raw", False)))
                    self._send_json(200 if res["ok"] else 503, res)
                else:
                    self._send_json(400, {"ok": False, "error": "unknown action"})
                return

            if mqtt_client is None:
                self._send_json(503, {"error": "replay mode or mqtt disconnected"})
                return

            if self.path == "/api/cmd":
                mqtt_client.publish(cmd_topic, json.dumps(data, ensure_ascii=False))
                self._send_json(200, {"ok": True, "topic": cmd_topic})
            elif self.path == "/api/sim":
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
    parser.add_argument("--replay", default=None, help="回放历史 JSONL 日志文件（无需 Broker）")
    parser.add_argument("--no-record", action="store_true", help="关闭 JSONL 审计录制")
    args = parser.parse_args()

    cfg = load_merged_config(args.config, args.port, args.broker, args.mqtt_port)
    rec_path = None
    if not args.replay and not args.no_record:
        rec_path = PROJECT_ROOT / "logs" / "ops_{}.jsonl".format(datetime.now().strftime("%Y%m%d_%H%M%S"))

    at_bridge = AtSerialBridge(port=args.at_port, baud=args.at_baud)
    store = DashboardStore(cfg, record_path=rec_path, at_bridge=at_bridge)
    mqtt_client = None

    if args.replay:
        store.set_connected(True)
        start_replay(store, args.replay)
    else:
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
            store.ingest_mqtt(msg.topic, payload)

        mqtt_client.on_connect = on_connect
        mqtt_client.on_disconnect = on_disconnect
        mqtt_client.on_message = on_message
        mqtt_client.connect_async(cfg["mqtt"].get("broker", "127.0.0.1"), int(cfg["mqtt"].get("port", 1883)), keepalive=30)
        mqtt_client.loop_start()

    httpd = ThreadingHTTPServer((args.host, args.web_port), make_handler(store, mqtt_client, cfg, at_bridge))
    at_st = at_bridge.status()
    print(
        "[web_dashboard] 已启动: http://{}:{}  (Broker={}:{}, AT={})".format(
            "localhost" if args.host == "0.0.0.0" else args.host,
            args.web_port,
            cfg["mqtt"].get("broker", "127.0.0.1"),
            cfg["mqtt"].get("port", 1883),
            "{}({})".format(at_st["port"], "已连接" if at_st["connected"] else "未连接") if at_st["port"] else "按需连接",
        ),
        flush=True,
    )
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        httpd.server_close()
        if mqtt_client is not None:
            mqtt_client.loop_stop()
            mqtt_client.disconnect()
        at_bridge.disconnect()
        store.close()


if __name__ == "__main__":
    main()
