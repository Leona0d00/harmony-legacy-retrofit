#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""本地 Web 运维看板后端（标准库 ThreadingHTTPServer + SSE + MQTT + JSONL 审计录制）。

用法：
  python tools/ops/web_dashboard.py --host 0.0.0.0 --port 8080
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
WEB_DIR = Path(__file__).resolve().parent / "web"
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

from common_config import add_common_args, load_merged_config  # noqa: E402


class DashboardStore:
    """维护看板实时状态、600 点温度历史、审计事件流与 SSE 订阅队列。"""

    def __init__(self, cfg, record_path=None):
        self.cfg = cfg
        self.lock = threading.Lock()
        self.history = deque(maxlen=600)
        self.events = deque(maxlen=80)
        self.subscribers = set()
        self.record_file = None
        if record_path is not None:
            record_path.parent.mkdir(parents=True, exist_ok=True)
            self.record_file = record_path.open("a", encoding="utf-8")

        alarm_cfg = cfg.get("alarm", {})
        self.state = {
            "mqtt_connected": False,
            "broker": "{}:{}".format(cfg["mqtt"].get("broker", "127.0.0.1"), cfg["mqtt"].get("port", 1883)),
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
                "therm_do": None,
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
        """更新 MQTT 连接状态并广播。"""
        with self.lock:
            self.state["mqtt_connected"] = bool(connected)
        self._broadcast("state", self.snapshot())

    def ingest_mqtt(self, topic, payload_dict, ts=None):
        """处理一条 MQTT 报文并更新状态、时间序列与控制指标。"""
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
                self.state["online"] = True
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
                self.state["actuator_bypassed"] = (payload_dict["active_source"] == "thermistor")
            if "actuator_bypassed" in payload_dict:
                self.state["actuator_bypassed"] = bool(payload_dict["actuator_bypassed"])
            if "source" in payload_dict:
                self.state["active_source"] = payload_dict["source"]
                self.state["actuator_bypassed"] = (payload_dict["source"] == "thermistor")

            if "point" in payload_dict:
                pname = payload_dict["point"]
                raw = payload_dict.get("raw", 0)
                scale = payload_dict.get("scale", 1) or 1
                val = round(raw / scale, 1) if scale > 1 else raw
                self.state["points"][pname] = val
                if pname == "温度":
                    alarm_flag = bool(payload_dict.get("alarm", 0))
                    self.state["alarm_active"] = alarm_flag
                    self.history.append({
                        "ts": round(now, 2),
                        "temp": val,
                        "coil": self.state["coil_on"],
                        "alarm": int(alarm_flag),
                    })
                    if alarm_flag and self._alarm_start_ts is None:
                        self._alarm_start_ts = now
                    if self.state["coil_on"]:
                        if self._cooling_min_t is None or val < self._cooling_min_t:
                            self._cooling_min_t = val
                    if not alarm_flag and self._alarm_start_ts is not None and val <= self.state["hysteresis_off"]:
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
                    if self.state["coil_on"] == 0 and self._cooling_min_t is not None:
                        diff = round(max(0.0, self.state["hysteresis_off"] - self._cooling_min_t), 2)
                        self.state["metrics"]["undershoot_c"] = diff
                        self._cooling_min_t = None
                self.events.appendleft({
                    "ts": datetime.fromtimestamp(now).strftime("%H:%M:%S"),
                    "kind": "action",
                    "text": "{} {} ({} -> {}) [{} / {}]".format(
                        payload_dict.get("actuator"),
                        payload_dict.get("action", "").upper(),
                        payload_dict.get("before"),
                        payload_dict.get("after"),
                        "OK" if payload_dict.get("ok") else "FAIL",
                        payload_dict.get("reason"),
                    ),
                    "ok": bool(payload_dict.get("ok", 0)),
                })
            elif payload_dict.get("boot"):
                self.events.appendleft({
                    "ts": datetime.fromtimestamp(now).strftime("%H:%M:%S"),
                    "kind": "boot",
                    "text": "节点上线 ({}) mode={}".format(payload_dict.get("ip", "--"), self.state["mode"]),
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
            st["online"] = st["last_seen"] > 0 and (now - st["last_seen"] < 60.0)
            st["since_seen_s"] = round(now - st["last_seen"], 1) if st["last_seen"] > 0 else None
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


def make_handler(store, mqtt_client, cfg):
    """构造绑定状态仓库与 MQTT 客户端的 HTTP 处理器类。"""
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
    parser = argparse.ArgumentParser(description="存量设备鸿蒙改造模组 - 本地 Web 运维看板")
    add_common_args(parser)
    parser.add_argument("--host", default="0.0.0.0", help="Web 监听地址（默认 0.0.0.0）")
    parser.add_argument("--web-port", type=int, default=8080, help="Web 端口（默认 8080）")
    parser.add_argument("--replay", default=None, help="回放历史 JSONL 日志文件（无需 Broker）")
    parser.add_argument("--no-record", action="store_true", help="关闭 JSONL 审计录制")
    args = parser.parse_args()

    cfg = load_merged_config(args.config, args.port, args.broker, args.mqtt_port)
    rec_path = None
    if not args.replay and not args.no_record:
        rec_path = PROJECT_ROOT / "logs" / "ops_{}.jsonl".format(datetime.now().strftime("%Y%m%d_%H%M%S"))

    store = DashboardStore(cfg, record_path=rec_path)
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

    httpd = ThreadingHTTPServer((args.host, args.web_port), make_handler(store, mqtt_client, cfg))
    print(
        "[web_dashboard] 已启动: http://{}:{}  (Broker={}:{})".format(
            "localhost" if args.host == "0.0.0.0" else args.host,
            args.web_port,
            cfg["mqtt"].get("broker", "127.0.0.1"),
            cfg["mqtt"].get("port", 1883),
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
        store.close()


if __name__ == "__main__":
    main()
