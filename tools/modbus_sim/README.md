# Modbus RTU 从站与热过程仿真器

本工具服务于 **RS485 备用工业总线通道与零硬件 SIL 仿真演示**。完整环境搭建与本地配置见
[docs/项目完整部署流程.md](../../docs/项目完整部署流程.md)。

```bash
# 启用热模型与交互命令（串口可通过 --port 覆盖）
python tools/modbus_sim/slave_rtu.py --port /dev/ttyACM0 --plant --interactive
```

常用交互命令：`show`、`temp <℃>`、`alarm`、`normal`、`plant on|off`、`load up|0`、
`stuck on|off`（继电器粘连）、`freeze on|off`（传感器卡死）、`speed <倍率>`、`quit`。
