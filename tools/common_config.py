#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""跨平台统一配置加载器。

加载优先级（从高到低）：
1. 命令行参数（--port / --broker / --mqtt-port）
2. 环境变量（RETROFIT_SERIAL_PORT / RETROFIT_MQTT_BROKER / RETROFIT_MQTT_PORT）
3. 本地私有覆盖文件 tools/config.local.yaml（已加入 .gitignore）
4. 默认配置文件 tools/config.yaml
"""

import os
from pathlib import Path

import yaml

TOOLS_DIR = Path(__file__).resolve().parent
CONFIG_DEFAULT = TOOLS_DIR / "config.yaml"
CONFIG_LOCAL = TOOLS_DIR / "config.local.yaml"


def _deep_merge(base, override):
    """递归合并字典，不修改入参原对象。"""
    merged = dict(base)
    for key, val in (override or {}).items():
        if isinstance(val, dict) and isinstance(merged.get(key), dict):
            merged[key] = _deep_merge(merged[key], val)
        else:
            merged[key] = val
    return merged


def add_common_args(parser):
    """为工具脚本的 ArgumentParser 注册统一的跨平台覆盖参数。

    Args:
        parser: argparse.ArgumentParser 实例。
    """
    parser.add_argument(
        "--config",
        default=str(CONFIG_DEFAULT),
        help="配置文件路径（默认 tools/config.yaml，并自动合并 config.local.yaml）",
    )
    parser.add_argument("--port", default=None, help="覆盖串口路径（如 /dev/ttyACM0 或 COM11）")
    parser.add_argument("--broker", default=None, help="覆盖 MQTT Broker 地址")
    parser.add_argument("--mqtt-port", type=int, default=None, help="覆盖 MQTT 端口")


def load_merged_config(config_path=None, port=None, broker=None, mqtt_port=None):
    """加载并按优先级合并配置。

    Args:
        config_path: 主配置文件路径，None 时使用 tools/config.yaml。
        port: CLI 覆盖串口路径。
        broker: CLI 覆盖 MQTT Broker 地址。
        mqtt_port: CLI 覆盖 MQTT 端口。

    Returns:
        合并后的配置字典。
    """
    path = Path(config_path) if config_path else CONFIG_DEFAULT
    with path.open("r", encoding="utf-8") as f:
        cfg = yaml.safe_load(f) or {}

    if path.resolve() == CONFIG_DEFAULT.resolve() and CONFIG_LOCAL.exists():
        with CONFIG_LOCAL.open("r", encoding="utf-8") as f:
            local_cfg = yaml.safe_load(f) or {}
        cfg = _deep_merge(cfg, local_cfg)

    cfg.setdefault("serial", {})
    cfg.setdefault("mqtt", {})

    env_port = os.environ.get("RETROFIT_SERIAL_PORT")
    env_broker = os.environ.get("RETROFIT_MQTT_BROKER")
    env_mport = os.environ.get("RETROFIT_MQTT_PORT")

    if env_port:
        cfg["serial"]["port"] = env_port
    if env_broker:
        cfg["mqtt"]["broker"] = env_broker
    if env_mport:
        cfg["mqtt"]["port"] = int(env_mport)

    if port:
        cfg["serial"]["port"] = port
    if broker:
        cfg["mqtt"]["broker"] = broker
    if mqtt_port is not None:
        cfg["mqtt"]["port"] = int(mqtt_port)

    return cfg
