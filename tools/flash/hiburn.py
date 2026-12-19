#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Hi3861 跨平台串口烧录工具（支持 Linux / WSL2 / Windows，仅依赖 pyserial）。

基于 Hi3861 官方 SDK（Apache-2.0）的 allinone 容器格式与 loaderboot 协议实现：
1. 解析并校验 Hi3861_wifiiot_app_allinone.bin 镜像表与 CRC16；
2. 115200 波特率下与芯片 ROM Boot 握手并切换至目标烧录波特率（默认 921600）；
3. 通过 YMODEM-1K 将 loaderboot 加载到片上 RAM；
4. 下发 CMD_DL_IMAGE(0xD2) 并通过 YMODEM-1K 烧写各 Flash 分区，支持进度条显示；
5. 烧录完成后自动下发 CMD_RESET(0x87) 复位启动新固件。

典型用法：
  python tools/flash/hiburn.py --port /dev/ttyUSB0 --file path/to/Hi3861_wifiiot_app_allinone.bin
  python tools/flash/hiburn.py --inspect --file path/to/Hi3861_wifiiot_app_allinone.bin
"""

import argparse
from dataclasses import dataclass
from pathlib import Path
import struct
import sys
import time

import serial

ALLINONE_MAGIC = 0xEFBEADDF
FRAME_START_FLAG = 0xDEADBEEF

CMD_ROM_HANDSHAKE = 0xF0
CMD_ACK = 0xE1
CMD_DL_IMAGE = 0xD2
CMD_RESET = 0x87

ACK_SUCCESS = 0x5A
ACK_FAILURE = 0xA5

IMAGE_TYPE_LOADER = 0
IMAGE_TYPE_NORMAL = 1

SOH = 0x01
STX = 0x02
EOT = 0x04
Y_ACK = 0x06
Y_NAK = 0x15
Y_CAN = 0x18
Y_CRC = 0x43  # 'C'

DEFAULT_BIN = (
    Path.home()
    / "hi3861_hdu_iot_application/src/out/hispark_pegasus/wifiiot_hispark_pegasus/"
    / "Hi3861_wifiiot_app_allinone.bin"
)


@dataclass
class PartitionImage:
    """单个 allinone.bin 内的子镜像条目。"""

    name: str
    start_index: int
    image_size: int
    burn_addr: int
    burn_size: int
    image_type: int
    data: bytes


def crc16_xmodem(data: bytes) -> int:
    """计算 CRC16-CCITT/XMODEM（多项式 0x1021，初值 0x0000）。"""
    crc = 0x0000
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            if crc & 0x8000:
                crc = ((crc << 1) ^ 0x1021) & 0xFFFF
            else:
                crc = (crc << 1) & 0xFFFF
    return crc


def parse_allinone(bin_path: Path):
    """解析并校验 Hi3861_wifiiot_app_allinone.bin 文件。

    Args:
        bin_path: allinone.bin 文件路径。

    Returns:
        PartitionImage 列表（通常包含 1 个 loader 与 1 个或多个业务分区镜像）。

    Raises:
        ValueError: 文件魔数、头长度或 CRC16 校验失败时抛出。
    """
    raw = bin_path.read_bytes()
    if len(raw) < 12:
        raise ValueError("镜像文件过短，不是合法的 allinone.bin")

    flag, hdr_crc, image_num, total_size = struct.unpack_from("<IHHI", raw, 0)
    if flag != ALLINONE_MAGIC:
        raise ValueError("魔数不匹配：0x{:08X}（期望 0x{:08X}）".format(flag, ALLINONE_MAGIC))

    head_len = 12 + image_num * 52
    if len(raw) < head_len:
        raise ValueError("镜像头被截断")

    calc_crc = crc16_xmodem(raw[6:head_len])
    if calc_crc != hdr_crc:
        raise ValueError("镜像头 CRC16 校验失败：calc=0x{:04X}, hdr=0x{:04X}".format(calc_crc, hdr_crc))

    images = []
    for idx in range(image_num):
        off = 12 + idx * 52
        name_b, start_idx, img_size, burn_addr, burn_size, img_type = struct.unpack_from("<32sIIIII", raw, off)
        name = name_b.split(b"\x00", 1)[0].decode("ascii", errors="replace")
        if start_idx + img_size > len(raw):
            raise ValueError("子镜像 {} 偏移越界".format(name))
        images.append(
            PartitionImage(
                name=name,
                start_index=start_idx,
                image_size=img_size,
                burn_addr=burn_addr,
                burn_size=burn_size,
                image_type=img_type,
                data=raw[start_idx : start_idx + img_size],
            )
        )
    return images, total_size


def build_cmd_frame(cmd_type: int, payload: bytes = b"") -> bytes:
    """按 Hi3861 uart_auth.h 规范组装命令帧（含 0xDEADBEEF 帧头与 CRC16）。"""
    pkt_size = 8 + len(payload) + 2
    head = struct.pack("<IHBB", FRAME_START_FLAG, pkt_size, cmd_type, (~cmd_type) & 0xFF)
    body = head + payload
    return body + struct.pack("<H", crc16_xmodem(body))


def wait_ack(ser: serial.Serial, timeout_s: float = 5.0) -> bool:
    """等待芯片返回 CMD_ACK(0xE1) 帧并校验 ACK_SUCCESS(0x5A)。"""
    deadline = time.time() + timeout_s
    buf = bytearray()
    magic = struct.pack("<I", FRAME_START_FLAG)

    while time.time() < deadline:
        chunk = ser.read(ser.in_waiting or 1)
        if not chunk:
            continue
        buf.extend(chunk)
        idx = buf.find(magic)
        if idx < 0:
            if len(buf) > 64:
                del buf[:-4]
            continue
        if idx > 0:
            del buf[:idx]
        if len(buf) < 12:
            continue
        _, pkt_size, ctype, _ = struct.unpack_from("<IHBB", buf, 0)
        if pkt_size < 12 or pkt_size > 1034:
            del buf[:4]
            continue
        if len(buf) < pkt_size:
            continue
        frame = bytes(buf[:pkt_size])
        del buf[:pkt_size]
        calc = crc16_xmodem(frame[:-2])
        recv = struct.unpack_from("<H", frame, pkt_size - 2)[0]
        if calc == recv and ctype == CMD_ACK:
            return frame[8] == ACK_SUCCESS
    return False


def _ymodem_send_packet(ser: serial.Serial, seq: int, payload: bytes, use_1k: bool) -> None:
    """发送单个 YMODEM 数据包并等待接收端 ACK，超时或 NAK 时自动重传。"""
    block_size = 1024 if use_1k else 128
    marker = STX if use_1k else SOH
    padded = payload + bytes([0x1A if seq > 0 else 0x00]) * (block_size - len(payload))
    crc = crc16_xmodem(padded)
    pkt = bytes([marker, seq & 0xFF, (~seq) & 0xFF]) + padded + struct.pack(">H", crc)

    for _ in range(10):
        ser.write(pkt)
        ser.flush()
        resp = ser.read(1)
        if resp and resp[0] == Y_ACK:
            return
        if resp and resp[0] == Y_CAN:
            raise RuntimeError("芯片取消了 YMODEM 传输")
    raise RuntimeError("YMODEM 第 {} 包重试 10 次仍未收到 ACK".format(seq))


def ymodem_send(ser: serial.Serial, filename: str, data: bytes, label: str = "") -> None:
    """使用 YMODEM-1K 协议向 Hi3861 发送完整二进制数据。"""
    deadline = time.time() + 15.0
    got_c = False
    while time.time() < deadline:
        b = ser.read(1)
        if b and b[0] == Y_CRC:
            got_c = True
            break
    if not got_c:
        raise RuntimeError("等待芯片 YMODEM 启动字符 'C' 超时")

    # 包 0：文件名 + 字节长度
    hdr = filename.encode("ascii", errors="ignore") + b"\x00" + str(len(data)).encode("ascii") + b"\x00"
    _ymodem_send_packet(ser, 0, hdr, use_1k=False)

    # 等待芯片确认后再次发送 'C' 进入数据阶段
    deadline = time.time() + 10.0
    while time.time() < deadline:
        b = ser.read(1)
        if b and b[0] == Y_CRC:
            break

    total = len(data)
    sent = 0
    seq = 1
    while sent < total:
        chunk = data[sent : sent + 1024]
        _ymodem_send_packet(ser, seq, chunk, use_1k=(len(chunk) > 128))
        sent += len(chunk)
        seq = (seq + 1) & 0xFF
        pct = int(sent * 100 / total)
        sys.stdout.write("\r[hiburn] {} {:3d}% ({}/{} B)".format(label or filename, pct, sent, total))
        sys.stdout.flush()
    sys.stdout.write("\n")

    # EOT 结束握手
    for _ in range(5):
        ser.write(bytes([EOT]))
        ser.flush()
        resp = ser.read(1)
        if resp and resp[0] == Y_ACK:
            break
    # 等待最后一个 'C' 后发空包 0 结束会话
    deadline = time.time() + 5.0
    while time.time() < deadline:
        b = ser.read(1)
        if b and b[0] == Y_CRC:
            break
    _ymodem_send_packet(ser, 0, b"", use_1k=False)


def flash_allinone(port: str, baud: int, bin_path: Path, reset_after: bool = True, handshake_timeout: float = 30.0) -> None:
    """执行完整 Hi3861 串口烧录流程。"""
    images, _ = parse_allinone(bin_path)
    loaders = [img for img in images if img.image_type == IMAGE_TYPE_LOADER]
    normals = [img for img in images if img.image_type == IMAGE_TYPE_NORMAL]
    if not loaders or not normals:
        raise ValueError("allinone.bin 缺少 loader 或业务分区镜像")

    loader = loaders[0]
    print("[hiburn] 镜像校验通过：loader={} ({} B)，业务分区 {} 个".format(loader.name, loader.image_size, len(normals)))

    with serial.Serial(port, baudrate=115200, timeout=0.01) as ser:
        ser.reset_input_buffer()
        ser.reset_output_buffer()

        # 阶段 1：115200 下每 20ms 高频非阻塞发送 ROM 握手包并持续解析持续缓冲，
        # 避免 WSL2 usbipd-win 虚拟串口的 tcdrain 阻塞与长间隔错过芯片短握手窗口。
        handshake_pkt = build_cmd_frame(CMD_ROM_HANDSHAKE, struct.pack("<IBBBB", baud, 8, 1, 0, 0))
        magic = struct.pack("<I", FRAME_START_FLAG)
        print("[hiburn] 正在连接 {}（115200 -> {}），请按一下开发板 RST 复位键...".format(port, baud), flush=True)

        deadline = time.time() + handshake_timeout
        next_send = 0.0
        rx_buf = bytearray()
        connected = False
        while time.time() < deadline:
            now = time.time()
            if now >= next_send:
                ser.write(handshake_pkt)
                next_send = now + 0.02

            chunk = ser.read(ser.in_waiting or 1)
            if not chunk:
                continue
            rx_buf.extend(chunk)
            while True:
                idx = rx_buf.find(magic)
                if idx < 0:
                    if len(rx_buf) > 128:
                        del rx_buf[:-4]
                    break
                if idx > 0:
                    del rx_buf[:idx]
                if len(rx_buf) < 12:
                    break
                _, pkt_size, ctype, _ = struct.unpack_from("<IHBB", rx_buf, 0)
                if pkt_size < 12 or pkt_size > 1034:
                    del rx_buf[:4]
                    continue
                if len(rx_buf) < pkt_size:
                    break
                frame = bytes(rx_buf[:pkt_size])
                del rx_buf[:pkt_size]
                calc = crc16_xmodem(frame[:-2])
                recv = struct.unpack_from("<H", frame, pkt_size - 2)[0]
                if calc == recv and ctype == CMD_ACK and frame[8] == ACK_SUCCESS:
                    connected = True
                    break
            if connected:
                break

        if not connected:
            raise TimeoutError("等待开发板复位握手超时（{}s），请检查串口号、供电与 RST 键".format(handshake_timeout))

        print("[hiburn] ROM 握手成功，切换波特率至 {}...".format(baud), flush=True)
        time.sleep(0.02)
        ser.baudrate = baud
        ser.timeout = 0.5
        ser.reset_input_buffer()

        # 阶段 2：下载 loaderboot 到片上 RAM，并等待 loaderboot 启动就绪 ACK（Entry loader）
        ymodem_send(ser, loader.name, loader.data, label="加载 loaderboot")
        if not wait_ack(ser, timeout_s=5.0):
            raise RuntimeError("loaderboot 启动就绪 ACK 超时")
        time.sleep(0.1)
        ser.reset_input_buffer()

        # 阶段 3：逐个烧写 Flash 业务分区
        for part in normals:
            erase_size = max(part.burn_size, ((part.image_size + 4095) // 4096) * 4096)
            dl_payload = struct.pack("<IIIB", part.burn_addr, part.image_size, erase_size, 0)
            ser.write(build_cmd_frame(CMD_DL_IMAGE, dl_payload))
            ser.flush()
            if not wait_ack(ser, timeout_s=10.0):
                raise RuntimeError("分区 {} 下发 CMD_DL_IMAGE 未收到 ACK".format(part.name))

            ymodem_send(ser, part.name, part.data, label="烧录 {}".format(part.name))
            if not wait_ack(ser, timeout_s=15.0):
                raise RuntimeError("分区 {} 写入完成确认 ACK 超时".format(part.name))
            print("[hiburn] 分区 {} 烧录成功 (addr=0x{:X}, size={} B)".format(part.name, part.burn_addr, part.image_size))

        # 阶段 4：自动复位运行新固件
        if reset_after:
            ser.write(build_cmd_frame(CMD_RESET))
            ser.flush()
            wait_ack(ser, timeout_s=2.0)
            print("[hiburn] 已发送软件复位命令，新固件正在启动。")


def main() -> None:
    parser = argparse.ArgumentParser(description="Hi3861 跨平台串口烧录工具（内置开源实现）")
    parser.add_argument("--port", default="/dev/ttyUSB0", help="开发板 CH340 串口路径（默认 /dev/ttyUSB0）")
    parser.add_argument("--baud", type=int, default=921600, help="烧录波特率（默认 921600）")
    parser.add_argument("--file", default=str(DEFAULT_BIN), help="Hi3861_wifiiot_app_allinone.bin 路径")
    parser.add_argument("--timeout", type=float, default=30.0, help="等待按 RST 握手的超时秒数（默认 30s）")
    parser.add_argument("--no-reset", action="store_true", help="烧录完成后不自动发送软件复位")
    parser.add_argument("--inspect", action="store_true", help="仅离线解析并校验 allinone.bin 结构，不操作串口")
    args = parser.parse_args()

    bin_path = Path(args.file).expanduser()
    if not bin_path.exists():
        raise SystemExit("错误: 未找到固件文件 {}".format(bin_path))

    if args.inspect:
        images, total_size = parse_allinone(bin_path)
        print("[inspect] 文件: {} ({} bytes, 声明总长={})".format(bin_path, bin_path.stat().st_size, total_size))
        for idx, img in enumerate(images):
            kind = "LOADER" if img.image_type == IMAGE_TYPE_LOADER else "NORMAL"
            print(
                "  [{}] {:<28s} type={:<6s} offset=0x{:X} size={} B burn_addr=0x{:X} burn_size={} B".format(
                    idx, img.name, kind, img.start_index, img.image_size, img.burn_addr, img.burn_size
                )
            )
        print("[inspect] CRC16 校验通过。")
        return

    flash_allinone(args.port, args.baud, bin_path, reset_after=not args.no_reset, handshake_timeout=args.timeout)


if __name__ == "__main__":
    main()
