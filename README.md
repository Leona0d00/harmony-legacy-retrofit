# 面向存量工业设备的开源鸿蒙边缘多维感知与运维控制终端

> 保留仓库名 `harmony-legacy-retrofit`。以 **Hi3861 板载 5 路实板多维传感器阵列 + `IO14 PWM5` 直流风扇闭环**为主演示与外挂感知入口，**RS485/Modbus RTU 总线**作为老旧 PLC / 工业仪表的备用扩展通道：
> **多维感知（热敏/光敏/雨滴/声音/触摸） / RS485 备用采集 → 边缘闭环决策（`auto` 迟滞 / `prop` 比例调速 / `manual` 滑条手调） → 受控执行（15ms PWM 消隐抗拉载误差） → MQTT 上报 → 4 标签页 Web 运维终端（含可折叠双通道 AT/MQTT 交互窗口）**。

项目采用 **跨平台双后端架构**（`hal/hi3861` + `hal/posix`）：同一套 C 协议栈与闭环控制代码，既可编译烧录到普中 Hi3861（OpenHarmony LiteOS-M）开发板，也可在任意 Linux / WSL2 主机上用原生 `gcc` 编译运行，实现零硬件软件在环（SIL）闭环演示与自动验收。

## 系统架构

```text
  [被控对象 / 存量设备]  <-- RS485 / Modbus RTU (FC03 批量读 / FC05 写线圈 / FC01 回读) -->
                                                                                              |
  +-------------------------------------------------------------------------------------------+
  |  边缘改造节点（同一套 C99 核心：app_core + control.c + modbus_rtu.c + device_profile）
  |    ├── Hi3861 后端 (hal/hi3861): 5路传感(IO11/5/10/7/9/13) + PWM5风扇(IO14, 15ms消隐) + AT Shell(UART0) + RS485备用(UART1/IO8) + Wi-Fi/MQTT
  |    └── Linux 后端  (hal/posix) : termios(/dev/ttyACM* 或 socat 虚拟串口) + POSIX TCP MQTT
  +-------------------------------------------------------------------------------------------+
                                              |
                            MQTT (report / alarm / action / cmd)
                                              v
  [4-Tab Web 运维终端 web_dashboard.py (总览灯牌 + 双轨温控功率曲线 + 滑条手调 + RS485仿真 + 内嵌AT/MQTT终端)]
```

## 核心特性

- **感知—决策—执行完整闭环**：支持 FC03 批量读、FC05 写线圈、FC01 写后回读校验、两位式回差控制（`auto`：≥80.0℃ 满功率开 / ≤60.0℃ 关，20℃ 窗口）与比例调速恒温控制（`prop`：功率随超温差值 0–100% 连续调节）、最短动作间隔与回读异常 `LOCKOUT` 锁定保护。
- **默认只读安全边界**：固件默认 `APP_CONTROL_ENABLE=0`（`readonly` 模式），演示或验收时按需开启 `auto` / `manual` 模式，不擅自改动现场原控制回路。
- **跨平台双后端（Hi3861 + Linux POSIX）**：业务、协议与控制逻辑零平台依赖；Linux 后端零外部 C 库依赖，`make` 一秒编译即可在任意 Linux 主机上跑通完整 C 固件闭环。
- **本地 Web 运维看板**：基于 Python 标准库 `ThreadingHTTPServer` + SSE + 单页零构建前端（无外网 CDN 依赖），支持实时曲线、执行器状态、审计回放与热模型故障注入。
- **5 路实板多维传感与 `IO14 PWM5` 闭环执行**：支持热敏（`IO11/ADC5`）、光敏（`IO5/ADC2` + `IO10`）、触摸（`IO7`，含 20ms 脉冲锁存）、声音（`IO9`，含 20ms 脉冲锁存）与雨滴（`IO13`）五路真机采集；直流风扇走 `IO14` 硬件 `PWM5` 10 kHz 调速（35–99% 死区映射），采样前自动执行 **15 ms 瞬停消隐**消除共电源拉载压降伪温升误差，RS485/Modbus 保留为备用工业总线通道。
- **4 标签页 Web 运维终端 + 内嵌双通道交互窗口**：单页零外网 CDN 依赖，含「监控总览（4 联多维灯牌）」「温控与功率双轨曲线」「执行器 0–100% 滑条手调台」「RS485 SIL 仿真与筛选审计」4 个标签页，并在右侧提供可折叠常驻交互终端（支持 **串口 AT 直连**［复用 `at_shell.py` 去刷屏过滤，可一键释放串口以便烧录］与 **MQTT 远程简写指令**双通道）。
- **一键自动化闭环验收**：`verify_closed_loop.py` 一条命令验证正常采集、越限自动开启、热模型降温迟滞关断与继电器粘连 `LOCKOUT` 保护。

## 3 分钟快速体验（Linux / WSL 零硬件原生闭环）

前置依赖：`gcc`、`make`、`socat`、`mosquitto`（监听 `1883`）、Python 3.9（推荐 `uv` 创建 `.venv`）。完整环境搭建见 [项目完整部署流程](docs/项目完整部署流程.md)。

```bash
# 1. 创建 Python 3.9 虚拟环境并安装依赖
uv venv --python 3.9 .venv && source .venv/bin/activate
uv pip install -r tools/requirements.txt

# 2. 编译 Linux 原生固件（零第三方 C 库依赖）
make -C firmware

# 3. 一键运行全闭环自动验收（正常采集 -> 越限驱动 ON -> 降温关断 OFF -> 继电器粘连 LOCKOUT）
python tools/verify/verify_closed_loop.py --with-posix-node --speed 10
```

如需打开 Web 运维看板观看实时降温曲线，请按 [项目完整部署流程（第 5 章）](docs/项目完整部署流程.md#第-5-章-完整演示流程教学) 启动 `socat`、`slave_rtu.py --plant`、`retrofit_node` 与 `web_dashboard.py`，浏览器访问 `http://localhost:8080`。

## 目录结构

```text
harmony-legacy-retrofit/
├── docker/hi3861/          # Hi3861 OpenHarmony Linux 编译容器 Dockerfile
├── scripts/                # SDK Linux 一键适配脚本与双模式编译脚本（Docker / 原生 CLI）
├── firmware/               # 双后端边缘节点固件（BUILD.gn 供 Hi3861；Makefile 供 Linux）
│   ├── include/            # app_config.h（默认脱敏）与 app_config.example.h 模板
│   └── src/
│       ├── hal/            # 硬件抽象层（hi3861/ 与 posix/ 双后端）
│       ├── protocol/       # 平台无关 Modbus RTU 主站（FC01/03/05/06）
│       ├── device/         # 设备与执行器档案（profiles/）
│       ├── logic/          # 阈值告警（alarm.c）与三态闭环控制（control.c）
│       └── app_core.c      # 跨平台主业务循环
├── tools/                  # 跨平台 PC 工具（Python 3.9+）
│   ├── config.example.yaml # 配置模板（本地覆盖写 config.local.yaml，不入 git）
│   ├── common_config.py    # 统一配置加载器（CLI > 环境变量 > local > 默认）
│   ├── flash/              # 内置跨平台 Hi3861 串口烧录工具（hiburn.py）
│   ├── modbus_sim/         # Modbus RTU 从站 + 一阶热过程仿真模型（SIL）
│   ├── ops/                # 4-Tab Web 运维终端（web_dashboard.py）、去刷屏串口 AT Shell（at_shell.py）与终端看板
│   └── verify/             # 闭环自动验收脚本（verify_closed_loop.py / verify_rs485.py）
└── docs/                   # 专题文档（部署、演示、驱动架构、契约、原理图）
```

## 文档导航

| 文档 | 内容 |
| :--- | :--- |
| [项目完整部署流程（Linux / WSL2）](docs/项目完整部署流程.md) | Linux / WSL2 前置依赖、串口对应、硬件接线、Docker/命令行双编译与烧录、零硬件/硬件在环演示与工业落地建议 |
| [Windows 端完整部署流程](docs/Windows端完整部署流程.md) | 纯 Windows 宿主机下的 Python/Mosquitto/DevEco 环境搭建、COM 口辨析、编译烧录、Web 看板闭环演示与排障 |
| [驱动与协议适配指南](docs/驱动与协议适配指南.md) | HAL 四层同构架构、HDF 迁移映射、新增设备/执行器与新协议指南 |
| [点位与通信契约](docs/点位与通信契约.md) | 保持寄存器、线圈与 MQTT（`report`/`alarm`/`action`/`cmd`）唯一契约事实源 |
| [普中传感器模块与外设接线参考](docs/普中传感器模块与外设接线参考.md) | 5 路实板传感器阵列 + `IO14 PWM5` 直流风扇接线、引脚占用与 15ms 消隐说明 |
| [普中-Hi3861开发板原理（部分）](docs/普中-Hi3861开发板原理（部分）.md) | 开发板原理图文本化与引脚核验依据 |
| [补充说明](补充说明.md) | OpenHarmony SDK 树外改动摘要与编译接入速查 |
