# 自动闭环验收速查

本工具服务于 **RS485 备用工业总线通道硬件在环（HIL）与零硬件 SIL 自动闭环验收**。
环境搭建见 [docs/项目完整部署流程.md](../../docs/项目完整部署流程.md)；验收前请先关闭
常驻 `slave_rtu.py` 以释放串口。

```bash
# 零硬件 Linux/WSL 原生全闭环验收（自动起 socat + retrofit_node）
python tools/verify/verify_closed_loop.py --with-posix-node --speed 10

# 物理 Hi3861 RS485 备用总线闭环验收
python tools/verify/verify_closed_loop.py --port /dev/ttyACM0 --speed 4

# v0.1 兼容只读三点位验收
python tools/verify/verify_rs485.py --port /dev/ttyACM0
```
