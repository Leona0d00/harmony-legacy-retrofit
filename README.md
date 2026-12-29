# 面向存量工业设备的开源鸿蒙边缘多维感知与运维控制终端

本项目以 **Hi3861 板载 5 路实板多维传感器阵列 + `IO14 PWM5` 直流风扇闭环**
为主演示与外挂感知入口，并保留 **RS485/Modbus RTU 总线**作为存量 PLC 及工业仪表的备用扩展通道：
**多维感知（热敏/光敏/雨滴/声音/触摸） / RS485 备用采集 → 边缘闭环决策
（`auto` 迟滞 / `prop` 比例调速 / `manual` 滑条手调） → 受控执行（15 ms PWM
消隐抗拉载误差） → MQTT 上报 → 4 标签页 Web 运维终端（含可折叠双通道 AT/MQTT
交互窗口）**。

项目采用 **跨平台双后端架构**（`hal/hi3861` + `hal/posix`）：同一套 C99 协议栈、
设备档案与闭环控制代码，既可编译烧录到普中 Hi3861（OpenHarmony LiteOS-M）开发板，
也可在任意 Linux / WSL2 主机上用原生 `gcc` 编译运行，支持零硬件软件在环（SIL）
闭环演示与自动化验收。

## 系统架构

```text
  [主通道：板载 5 路多维传感阵列 + 实体直流风扇]        [备用通道：存量设备 / PLC]
    热敏(IO11/ADC5) · 光敏(IO5/IO10) · 雨滴(IO13)        RS485 / Modbus RTU
    声音(IO9) · 触摸(IO7) · 风扇 PWM5(IO14, 15ms消隐)    (UART1 IO0/IO1 + EN IO8)
                          |                                        |
                          +-------------------+--------------------+
                                              v
  +-----------------------------------------------------------------------------+
  |  边缘节点核心（C99：app_core + control.c + modbus_rtu.c + device_profile）  |
  |    ├── hal/hi3861 : 5路传感 + PWM5 + AT Shell(UART0) + RS485 + Wi-Fi/MQTT   |
  |    └── hal/posix  : termios(/dev/ttyACM* 或 socat) + POSIX TCP MQTT         |
  +-----------------------------------------------------------------------------+
                                              |
                            MQTT (report / alarm / action / cmd)
                                              v
  [4-Tab Web 运维终端 web_dashboard.py]
    Tab 1 监控总览 (4 联灯牌)   | Tab 2 温控与功率双轨曲线
    Tab 3 执行器手调台 (0-100%) | Tab 4 RS485 SIL 仿真与审计
    右侧常驻折叠终端：串口 AT 直连（去刷屏过滤 / 一键释放串口）+ MQTT 远程指令
```

## 核心特性

- **5 路实板多维传感与 `IO14 PWM5` 闭环执行**：支持热敏（`IO11/ADC5`）、光敏
  （`IO5/ADC2` + `IO10`）、触摸（`IO7`，含 20 ms 脉冲锁存）、声音（`IO9`，
  含 20 ms 脉冲锁存）与雨滴（`IO13`）五路真机采集；直流风扇走 `IO14` 硬件
  `PWM5` 10 kHz 调速（35%–99% 死区映射），采样前自动执行 **15 ms 瞬停消隐**
  消除共电源拉载压降导致的伪温升误差。
- **4 标签页 Web 运维终端 + USB 串口免网兜底 + 在线配网**：基于 Python 标准库
  `ThreadingHTTPServer` 与单页零外网 CDN 前端构建，提供「监控总览」「温控与
  功率曲线」「执行器手调台」「RS485 仿真与审计」4 个视图；顶栏支持 **`自动` /
  `MQTT` / `USB 串口`** 三态一键切换（无 Wi-Fi/无 Mosquitto 时单根 Type-C 线
  即可全功能运行），右侧提供可折叠双通道交互终端（含一键释放串口）与 **Flash KV
  在线配网（支持只改 Wi-Fi + `18830/UDP` 自动发现主机 Broker IP，免重编烧录）**。
- **多模式闭环控制与默认只读安全边界**：固件默认 `APP_CONTROL_ENABLE=0`
  （`readonly` 安全模式），演示或验收时可切换为 `auto`（两位式回差）、`prop`
  （比例调速恒温）或 `manual`（0%–100% 滑条手调）；RS485 通道支持写后回读校验、
  最短动作间隔与故障 `LOCKOUT` 锁定保护。
- **跨平台双后端架构与 RS485 备用工业总线**：业务、协议与控制逻辑零平台依赖；
  板端保留 `UART1 + IO8`（MAX3485）作为老旧仪表/PLC 备用扩展总线，与 5 路传感
  及风扇引脚零冲突；Linux 后端零第三方 C 库依赖，`make` 一秒编译即可跑通完整
  C 固件闭环。
- **板端内置 UART0 AT Shell 与一键自动化验收**：固件内置轻量串口 Shell
  （`AT+SHHELP`、`AT+STATUS`、`AT+READ`、`AT+SRC`、`AT+MODE`、`AT+CAL`、
  `AT+REBOOT`），配套去刷屏交互工具 `at_shell.py`；`verify_closed_loop.py`
  可一键验收采集、越限开启、降温关断与粘连 `LOCKOUT` 保护。

## 3 分钟快速体验（Linux / WSL 零硬件原生闭环）

前置依赖：`gcc`、`make`、`socat`、`mosquitto`（监听 `1883`）、Python 3.9
（推荐 `uv` 创建 `.venv`）。完整环境搭建见
[项目完整部署流程](docs/项目完整部署流程.md)。

```bash
# 1. 创建 Python 3.9 虚拟环境并安装依赖
uv venv --python 3.9 .venv && source .venv/bin/activate
uv pip install -r tools/requirements.txt

# 2. 编译 Linux 原生固件（零第三方 C 库依赖）
make -C firmware

# 3. 一键运行 RS485 SIL 全闭环自动验收（正常采集 -> 开启 -> 关断 -> LOCKOUT）
python tools/verify/verify_closed_loop.py --with-posix-node --speed 10
```

- **实板 5 路传感 + `IO14 PWM5` 风扇主演示**：见
  [项目完整部署流程 §5.1](docs/项目完整部署流程.md#51-主演示路线5-路实板多维传感--io14-pwm5-直流风扇--4-tab-web-运维终端)。
- **零硬件 Web 看板实时曲线演示**：见
  [项目完整部署流程 §5.3](docs/项目完整部署流程.md#53-备用路线零硬件-linux--wsl-原生闭环演示rs485-sil)。

## 目录结构

```text
harmony-legacy-retrofit/
├── docker/hi3861/          # Hi3861 OpenHarmony Linux 编译容器 Dockerfile
├── scripts/                # SDK Linux 一键适配脚本与双模式编译脚本（Docker / 原生 CLI）
├── firmware/               # 双后端边缘节点固件（BUILD.gn 供 Hi3861；Makefile 供 Linux）
│   ├── include/            # app_config.h（默认脱敏）与 app_config.example.h 模板
│   └── src/
│       ├── hal/            # 硬件抽象层（hi3861/ 与 posix/ 双后端：串口/传感/Shell/网络）
│       ├── protocol/       # 平台无关 Modbus RTU 主站（FC01/03/05/06）
│       ├── device/         # 设备与执行器档案（profiles/）
│       ├── logic/          # 阈值告警（alarm.c）与多模式闭环控制（control.c）
│       └── app_core.c      # 跨平台主业务循环
├── tools/                  # 跨平台 PC 工具（Python 3.9+）
│   ├── config.example.yaml # 配置模板（本地覆盖写 config.local.yaml，不入 git）
│   ├── common_config.py    # 统一配置加载器（CLI > 环境变量 > local > 默认）
│   ├── flash/              # 内置跨平台 Hi3861 串口烧录工具（hiburn.py）
│   ├── modbus_sim/         # RS485 备用通道 Modbus 从站与热过程仿真器（SIL）
│   ├── ops/                # 4-Tab Web 运维终端（web_dashboard.py）与去刷屏 AT Shell（at_shell.py）
│   └── verify/             # 闭环自动验收脚本（verify_closed_loop.py / verify_rs485.py）
└── docs/                   # 专题文档（部署、接线、契约、驱动架构、原理图）
```

## 文档导航

| 文档 | 内容 |
| :--- | :--- |
| [项目完整部署流程（Linux / WSL2）](docs/项目完整部署流程.md) | Linux / WSL2 前置依赖、5 路传感与风扇主接线、串口识别、双模式编译烧录、4-Tab 主演示与 AT Shell、RS485 备用路线及工业落地建议 |
| [Windows 端完整部署流程](docs/Windows端完整部署流程.md) | 纯 Windows 宿主机下的 Python/Mosquitto/DevEco 搭建、COM 口辨析、编译烧录、5 路传感主演示、AT Shell 与 RS485 备用验收 |
| [点位与通信契约](docs/点位与通信契约.md) | 5 路板载传感点位、统一控制律、备用 Modbus 寄存器/线圈、MQTT 报文与 AT/桥接 API 唯一事实源 |
| [普中传感器模块与外设接线参考](docs/普中传感器模块与外设接线参考.md) | 拼板模块识别、直流风扇接线、5 路传感 + `IO14 PWM5` + RS485 备用引脚定稿总览与 15 ms 消隐说明 |
| [驱动与协议适配指南](docs/驱动与协议适配指南.md) | HAL 四层同构架构（含 `hal_sensor` 与 `hal_shell`）、HDF 迁移映射、设备/协议/AT 命令扩展指南 |
| [普中-Hi3861开发板原理（部分）](docs/普中-Hi3861开发板原理（部分）.md) | 开发板原理图文本化与硬件引脚核验依据 |
| [补充说明](补充说明.md) | OpenHarmony SDK 树外改动摘要、编译接入与引脚占用速查 |
