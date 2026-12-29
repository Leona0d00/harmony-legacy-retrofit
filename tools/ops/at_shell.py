#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Hi3861 板端 AT Shell 串口交互工具（自动过滤后台 MQTT 刷屏日志）。

用法：
  # 交互模式（默认过滤 pubTopic/pubData 等周期日志，终端清爽不打断输入）
  python tools/ops/at_shell.py --port /dev/ttyUSB0

  # 单条命令模式（适合脚本自动化）
  python tools/ops/at_shell.py --port /dev/ttyUSB0 --cmd AT+STATUS

  # 显示全部原始串口日志（不过滤）
  python tools/ops/at_shell.py --port /dev/ttyUSB0 --raw
"""

import argparse
import sys
import time

import serial

# 后台周期上报与断网重试产生的噪声前缀，默认在交互模式下自动隐藏。
NOISE_PREFIXES = (
    "pubTopic:",
    "pubData:",
    "Send MQTT_Data Fail",
    "transport_sendPacketBuffer",
    "Server shut down successfully",
    "Failed to connect to the server",
    "+NOTICE:",
    "@TELEM:",
)


def is_noise_line(line):
    """判断单行串口输出是否属于后台周期上报噪声。"""
    stripped = line.strip()
    if not stripped:
        return True
    for prefix in NOISE_PREFIXES:
        if stripped.startswith(prefix):
            return True
    return False


def send_and_read(ser, cmd, timeout_s=1.2, show_raw=False):
    """向串口发送单条 AT 命令并读取过滤后的响应行。

    Args:
        ser: 已打开的 pyserial Serial 实例。
        cmd: 待发送的命令字符串（不含结尾 CRLF）。
        timeout_s: 等待完整响应（以 OK/ERROR 结尾）的超时秒数。
        show_raw: 为 True 时保留全部原始输出，不进行噪声过滤。

    Returns:
        过滤后的响应文本列表。
    """
    ser.reset_input_buffer()
    ser.write((cmd + "\r\n").encode("ascii", errors="ignore"))
    ser.flush()

    deadline = time.time() + timeout_s
    lines = []
    raw_buf = b""

    while time.time() < deadline:
        chunk = ser.read(512)
        if chunk:
            raw_buf += chunk
            while b"\n" in raw_buf:
                raw_line, raw_buf = raw_buf.split(b"\n", 1)
                text = raw_line.decode("utf-8", errors="replace").strip("\r\n")
                # 忽略命令自身回显与后台噪声行，仅保留有效应答。
                if text.strip() == cmd.strip():
                    continue
                if show_raw or not is_noise_line(text):
                    lines.append(text)
                if text.strip() == "OK" or text.strip().startswith("ERROR"):
                    return lines
        else:
            if lines and (time.time() + 0.25 > deadline):
                break

    if raw_buf:
        tail = raw_buf.decode("utf-8", errors="replace").strip("\r\n")
        if tail and (show_raw or not is_noise_line(tail)):
            lines.append(tail)
    return lines


def print_local_help():
    """打印交互工具内置的快捷命令说明。"""
    print(
        "内置快捷指令：\n"
        "  /raw        切换是否显示后台 pubTopic/MQTT 原始日志\n"
        "  /motor on   快捷打开 IO14 直流电机（自动配置 IO14 输出并置高）\n"
        "  /motor off  快捷关闭 IO14 直流电机\n"
        "  /help       显示本帮助（查板端命令请直接输入 AT+SHHELP）\n"
        "  /quit       退出交互终端（也可按 Ctrl+C）"
    )


def run_interactive(ser, show_raw=False):
    """启动干净的请求-响应交互循环，避免后台日志冲刷命令行。"""
    print("已连接 {} ({} bps)。默认已过滤后台 MQTT 日志，输入 AT+SHHELP 或 /help 查看命令。".format(
        ser.port, ser.baudrate
    ))
    while True:
        try:
            cmd = input("hi3861> ").strip()
        except (EOFError, KeyboardInterrupt):
            print("\n已退出。")
            break

        if not cmd:
            continue
        low = cmd.lower()
        if low in ("/quit", "quit", "exit"):
            break
        if low == "/help":
            print_local_help()
            continue
        if low == "/raw":
            show_raw = not show_raw
            print("[at_shell] 原始日志显示：{}".format("开启" if show_raw else "关闭（已过滤）"))
            continue
        if low == "/motor on":
            for sub in ("AT+SETIOMODE=14,4,0", "AT+GPIODIR=14,1", "AT+WTGPIO=14,1"):
                out = send_and_read(ser, sub, timeout_s=0.8, show_raw=show_raw)
                print("  {} -> {}".format(sub, " | ".join(out) if out else "(无响应)"))
            continue
        if low == "/motor off":
            out = send_and_read(ser, "AT+WTGPIO=14,0", timeout_s=0.8, show_raw=show_raw)
            print("  AT+WTGPIO=14,0 -> {}".format(" | ".join(out) if out else "(无响应)"))
            continue

        out = send_and_read(ser, cmd, timeout_s=1.5, show_raw=show_raw)
        if out:
            for line in out:
                print(line)
        else:
            print("(无响应，请确认串口号或命令是否以 AT+ 开头)")


def main():
    """解析命令行参数并执行单条发送或交互式 AT Shell。"""
    parser = argparse.ArgumentParser(description="Hi3861 板端 AT Shell 串口交互工具（自动过滤刷屏日志）")
    parser.add_argument("--port", default="/dev/ttyUSB0", help="开发板 USB 串口路径（如 /dev/ttyUSB0 或 COM12）")
    parser.add_argument("--baud", type=int, default=115200, help="波特率（默认 115200）")
    parser.add_argument("--cmd", default=None, help="单条命令模式：发送一条 AT 命令后直接退出")
    parser.add_argument("--raw", action="store_true", help="显示全部原始串口输出（不过滤 pubTopic 等日志）")
    args = parser.parse_args()

    try:
        ser = serial.Serial(args.port, args.baud, timeout=0.15, dsrdtr=False, rtscts=False)
    except Exception as exc:
        print("[at_shell] 打开串口失败 ({}): {}".format(args.port, exc), file=sys.stderr)
        sys.exit(1)

    with ser:
        if args.cmd:
            out = send_and_read(ser, args.cmd, timeout_s=1.5, show_raw=args.raw)
            for line in out:
                print(line)
        else:
            run_interactive(ser, show_raw=args.raw)


if __name__ == "__main__":
    main()
