# Windows 端完整部署流程（环境搭建 · 编译烧录 · 完整演示）

本文档提供纯 Windows 宿主机下的端到端部署、固件编译烧录、**5 路实板多维传感 +
`IO14 PWM5` 直流风扇主演示**、AT Shell 交互调试与 **RS485 备用工业总线验收**指南。
如需在 **Linux 或 WSL2** 下部署（含零硬件 `socat` + Linux 原生 C 固件闭环），请参阅
[项目完整部署流程](项目完整部署流程.md)。

---

## 第 1 章 部署总览、能力边界与端口规划

### 1.1 纯 Windows 能力边界

| 能力 | 纯 Windows 支持情况 | 说明 |
| :--- | :--- | :--- |
| **Hi3861 固件编译与烧录** | 完整支持 | DevEco Device Tool 3.1.0.400 / `hb build` + `BurnTool.exe` 或内置 `hiburn.py` |
| **主通道：5 路实板传感 + `IO14 PWM5` 风扇闭环** | 完整支持 | 仅需 1 根 Type-C 线 + 纯 2.4GHz WPA2 Wi-Fi，通过 MQTT 对接 4-Tab Web 运维终端 |
| **4-Tab Web 运维终端 + 双通道交互终端** | 完整支持 | `web_dashboard.py --at-port COMx`，右侧支持串口 AT 直连与 MQTT 远程指令 |
| **板端内置 UART0 AT Shell** | 完整支持 | `python tools\ops\at_shell.py --port COMx`（自动过滤后台 `pubTopic` 刷屏） |
| **备用通道：RS485/Modbus 硬件在环（HIL）** | 完整支持 | 额外接入 USB-RS485（`COMx`）⇄ MAX3485 ⇄ Hi3861，`verify_closed_loop.py --port COMx` 一键验收 |
| **无硬件备用演示** | 部分支持 | 可用 `tools\sim\sim_device.py` 纯 MQTT 模拟看板；依赖 Linux `termios`/`socat` 的原生 C 固件 `retrofit_node` 需在 Linux/WSL2 下运行 |

### 1.2 端口与串口规划

| 端口 / 设备 | 用途 | 监听范围 / 设备名 | 冲突与防火墙注意事项 |
| :--- | :--- | :--- | :--- |
| `1883/TCP` | Mosquitto MQTT Broker | `0.0.0.0:1883` | Mosquitto 2.x 默认仅监听本机且禁匿名，须开启全网卡监听并在 Windows 防火墙放行 `1883/TCP` 入站；若本机同时装有 WSL2 `mirrored` 模式，切勿与 WSL Mosquitto 同时监听 `1883` |
| `8080/TCP` | 4-Tab Web 运维终端（`--web-port` 可改） | `0.0.0.0:8080` | 端口冲突时用 `--web-port 8088`；局域网访问需放行入站防火墙 |
| `18830/UDP` | 局域网 Broker 自动发现应答（`--discover-port`） | `0.0.0.0:18830` | 配合板端 `AT+MQTT=auto` 自动发现本机 IP；局域网需放行入站 `18830/UDP` |
| `COMx`（CH340C） | Hi3861 烧录（921600）、日志、AT Shell、在线配网与 **USB 串口免 MQTT 兜底**（115200） | 如 `COM8`（按设备管理器复核） | 烧录前须退出 `at_shell.py` 或在 Web 右侧点击「释放串口」；Web 端全双工桥支持遥测与 AT 并发 |
| `COMx`（CH343） | 备用 USB-RS485 Modbus RTU 总线（仅启用备用总线时需要） | 如 `COM11`（按设备管理器复核） | 常驻 `slave_rtu.py` 与自动验收脚本互斥；主线 5 路传感演示无需接入 |
| 蓝牙虚拟串口 | `BTHENUM` 蓝牙端口 | 如 `COM3` / `COM5` | **不可**用于烧录、AT Shell 或 RS485 |

---

## 第 2 章 前置环境与依赖搭建

### 2.1 Python 3.8 / 3.9 与项目专属虚拟环境

DevEco Device Tool 3.1.0.400 与旧版 `hb` 硬性要求 **官方 Python 3.8 或 3.9（64-bit，
勿使用 Anaconda）**，安装时勾选 `Add Python to PATH`。

在项目目录创建并激活专属 `.venv`：

```powershell
cd D:\hi3861_hdu_iot_application\src\project
py -3.9 -m venv .venv

# 若 PowerShell 提示「禁止运行脚本」，先执行一次当前用户授权：
Set-ExecutionPolicy -Scope CurrentUser RemoteSigned

.\.venv\Scripts\Activate.ps1
python -m pip install -r tools\requirements.txt
```

*(如使用 `cmd`，改用 `.\.venv\Scripts\activate.bat` 激活。)*

### 2.2 Mosquitto MQTT Broker 与防火墙配置

1. 安装 Windows 版 [Eclipse Mosquitto](https://mosquitto.org/download/)（默认路径
   `C:\Program Files\mosquitto`）。
2. 以管理员身份编辑 `C:\Program Files\mosquitto\mosquitto.conf`，在文件末尾追加两行
   （允许局域网设备免密接入；生产安全加固见
   [项目完整部署流程 §7.3](项目完整部署流程.md#73-替换匿名本地-broker-与内存看板--生产级运维平台)）：

   ```conf
   listener 1883 0.0.0.0
   allow_anonymous true
   ```

3. 在 **管理员 PowerShell** 中启动服务并放行入站防火墙：

   ```powershell
   Set-Service mosquitto -StartupType Automatic
   Restart-Service mosquitto
   Get-Service mosquitto

   New-NetFirewallRule -DisplayName "Retrofit-MQTT-1883" -Direction Inbound -Protocol TCP -LocalPort 1883 -Action Allow
   New-NetFirewallRule -DisplayName "Retrofit-Dashboard-8080" -Direction Inbound -Protocol TCP -LocalPort 8080 -Action Allow
   ```

4. 确认本机在纯 2.4GHz 热点或局域网下的 IPv4 地址（供板端连接 Broker）：

   ```powershell
   ipconfig
   ```

### 2.3 本地私有配置初始化（脱敏隔离）

本地私有配置均已加入 `.gitignore`，不会提交到公开仓库：

```powershell
Copy-Item tools\config.example.yaml tools\config.local.yaml
Copy-Item firmware\include\app_config.example.h firmware\include\app_config.local.h
```

1. **主线必配 `firmware\include\app_config.local.h`**：填写纯 **2.4GHz WPA2** Wi-Fi
   热点名称、密码、本机局域网 IP（作为 `APP_MQTT_BROKER_IP`）；闭环演示时将
   `APP_CONTROL_ENABLE` 设为 `1`（默认 `0` 为只读安全边界）。
2. **备用 RS485 按需配置 `tools\config.local.yaml`**：仅在启用备用 RS485 总线或跨机
   Broker 时，将 `serial.port` 改为本机 USB-RS485 的 `COMx`（如 `COM11`），将
   `mqtt.broker` 改为 `127.0.0.1` 或目标 IP。

### 2.4 开发工具、SDK 短路径与串口驱动

1. **VS Code + DevEco Device Tool 3.1.0.400**：安装 VS Code（建议装 `C/C++`、`GN`、
   `CodeLLDB` 插件）及 DevEco Device Tool 3.1.0.400，安装路径不含中文与空格。
2. **SDK 与编译器放盘符根目录**：由于 Windows 存在 **260 字符路径上限**，必须将 Hi3861
   SDK 与 `DevTools_Hi3861V100_v1.0` 解压到盘符根目录：
   - SDK：`D:\hi3861_hdu_iot_application`
   - 工具链：`D:\DevTools_Hi3861V100_v1.0`
3. **CH340 / CH343 串口驱动**：插入开发板（与可选 USB-RS485），若设备管理器出现黄色
   感叹号，运行厂商资料中的 `CH341SER\SETUP.EXE` 安装驱动。

---

## 第 3 章 硬件连接与 Windows 串口辨析

### 3.1 板端硬件接线

- **主通道（5 路实板传感阵列 + `IO14 PWM5` 直流风扇）**：完整接线表与 15 ms 消隐说明
  直接参见 [项目完整部署流程 §3.1](项目完整部署流程.md#31-主接入方案5-路多维传感器阵列--io14-pwm5-直流风扇接线)
  与 [普中传感器模块与外设接线参考](普中传感器模块与外设接线参考.md)。
- **备用通道（MAX3485 / RS485 工业总线，可选）**：接线表与安全注意参见
  [项目完整部署流程 §3.2](项目完整部署流程.md#32-备用通道max3485--rs485-工业总线接线可选)
  与 [普中-Hi3861开发板原理（部分）](普中-Hi3861开发板原理（部分）.md)。

### 3.2 在 Windows 中精确识别串口

主演示仅需插入开发板 Type-C 线（CH340C）；启用备用 RS485 时再额外插入 USB-RS485 转换器。
打开 **设备管理器 → 端口（COM 和 LPT）**，或在已激活 `.venv` 的终端运行：

```powershell
pyserial-ports -v
```

按芯片名称与用途区分串口（严禁误用蓝牙虚拟串口）：

| 设备管理器显示名称 | 芯片 | 用途 | 对应参数 |
| :--- | :--- | :--- | :--- |
| `USB-SERIAL CH340 (COMx)` | 板载 CH340C | 固件烧录（921600）、UART0 日志、AT Shell 与 Web 串口直连（115200） | `BurnTool.exe` / `hiburn.py --port COMx` / `at_shell.py --port COMx` / `web_dashboard.py --at-port COMx` |
| `USB-Enhanced-SERIAL CH343 (COMx)`（或 FT232/CP2102） | USB-RS485 转换器（备用） | 备用 Modbus RTU 业务总线（9600 8N1） | `tools\config.local.yaml` 的 `serial.port` 或 `--port COMx` |
| `标准蓝牙串行链接 (COMx)` | 蓝牙虚拟串口 | **不可使用** | 跳过 |

> **释放串口提示**：`BurnTool.exe` / `hiburn.py`、`at_shell.py` 与 `web_dashboard.py --at-port`
> 共用同一 CH340 口；烧录前务必先点击 Web 右侧交互终端中的 **「释放串口」** 或关闭其它工具。

---

## 第 4 章 Hi3861 固件接入、编译与烧录

### 4.1 中文 Windows 必做：修复 `hb` GBK 编码崩溃

中文 Windows 控制台默认 GBK 编码会导致旧版 `hb` 读取构建输出时报 `UnicodeDecodeError`
并误判编译失败。打开 `D:\hi3861_hdu_iot_application\src\build\lite\hb\common\utils.py`：

- 为 `Popen(...)` 补充 `errors='ignore'`；
- 为 `get_failed_log` 中的两处 `open(...)` 补充 `errors='replace'`。

### 4.2 接入编译目标与确认产品名

编辑 `D:\hi3861_hdu_iot_application\src\applications\sample\wifi-iot\app\BUILD.gn`，
将 `features` 切换为本项目固件目标：

```gn
lite_component("app") {
    features = [
        # "//vendor/pzkj/pz_hi3861/demo:demo",
        "//project/firmware:project",
    ]
}
```

> 编译产品目标固定为 **`wifiiot_hispark_pegasus`**（`vendor\pzkj\pz_hi3861\` 仅提供板级
> BSP 与例程，不存在名为 `pz_hi3861` 的构建产品）。

### 4.3 编译固件

在 VS Code DevEco Device Tool 中导入 `D:\hi3861_hdu_iot_application`（SOC 选 `HI3861`、
开发板选 `hi3861`、框架选 `hb`，`compiler_bin_path` 指向 `D:\DevTools_Hi3861V100_v1.0`），
依次点击 **Clean → Build**（或命令行在 `src\` 目录执行 `hb build -f`）。

编译成功后生成全量烧录文件：
`D:\hi3861_hdu_iot_application\src\out\hispark_pegasus\wifiiot_hispark_pegasus\Hi3861_wifiiot_app_allinone.bin`。

### 4.4 固件烧录（两种方式任选）

#### 方式 A：`BurnTool.exe` / `HiBurn.exe` 图形烧录（推荐）

1. 打开 `D:\DevTools_Hi3861V100_v1.0\burntool\BurnTool.exe`（或 `HiBurn.exe`）。
2. 选择板载 CH340 对应的 `COMx`，在 `Setting → Com settings` 中将波特率设为 `921600`（8N1）。
3. 点击 `Select file`，选中 `Hi3861_wifiiot_app_allinone.bin`。
4. 勾选 `Auto burn` → 点击 `Connect`（输出框显示 `Connecting...`）→ **按一次开发板 RST 键**。
5. 看到 `Execution Successful` 后点击 **`Disconnect`** 释放串口。

#### 方式 B：仓库内置命令行烧录（`tools\flash\hiburn.py`）

```powershell
.\.venv\Scripts\Activate.ps1
python tools\flash\hiburn.py `
  --port COM8 `
  --baud 921600 `
  --file D:\hi3861_hdu_iot_application\src\out\hispark_pegasus\wifiiot_hispark_pegasus\Hi3861_wifiiot_app_allinone.bin
```

终端提示「请按一下开发板 RST 复位键...」时按一次 RST 键即可完成烧录并自动软件复位。

### 4.5 启动日志核验

使用 `.venv` 自带的 `pyserial-miniterm` 打开 CH340 日志串口（退出按 `Ctrl+]`），再按一次
开发板 **RST** 键：

```powershell
pyserial-miniterm COM8 115200
```

确认出现以下 4 条日志即表示板端运行正常：

- `[project] AT shell ready (try AT+SHHELP)`
- `[project] device=普中演示从站 v1 protocol=modbus-rtu points=3 actuators=1 mode=... src=auto poll_ms=...`
- `[project] wifi connected, ip=...`（建议使用纯 **2.4GHz WPA2** 路由或热点；部分新版手机
  Wi-Fi 6 / WPA3 混合热点可能触发旧 SDK `wpa_supp` 异常）
- `[project] boot report sent: ...`

---

## 第 5 章 完整演示与自动验收流程（PowerShell）

### 5.1 主演示路线：5 路实板传感 + `IO14 PWM5` 风扇 + 4-Tab Web 运维终端

#### 启动前 4 项核对

1. 5 路传感器与 `IO14 PWM5` 直流风扇已按规范接线；
2. `firmware\include\app_config.local.h` 已填纯 2.4GHz WPA2 Wi-Fi、本机局域网 IP 与
   `APP_CONTROL_ENABLE 1`，并已完成编译烧录；
3. Windows `mosquitto` 服务正在运行且防火墙已放行 `1883/TCP`；
4. 板载 CH340 的 `COMx` 未被 `BurnTool` 或串口助手占用。

#### 启动命令与 4-Tab 操作

激活 `.venv` 后启动 4-Tab Web 运维终端（将 `COM8` 替换为本机 CH340 端口号）：

```powershell
.\.venv\Scripts\Activate.ps1

# 常规启动（默认 auto：优先 MQTT，断网时可在顶栏一键切「USB 串口」兜底）
python tools\ops\web_dashboard.py --host 0.0.0.0 --web-port 8080 --at-port COM8

# 纯离线 USB 串口模式（无需 Wi-Fi 或 Mosquitto）
python tools\ops\web_dashboard.py --host 0.0.0.0 --web-port 8080 --link-mode serial --at-port COM8
```

- **顶栏三态连接切换与板端 Wi-Fi 开关**：支持在 **`自动`** / **`MQTT`** / **`USB 串口`** 间一键切换，并提供 **`板端 Wi-Fi: 开/关`** 一键切换纯串口零等待模式（500 ms / 2 Hz 高频刷新）；也可在右侧折叠面板 **「板卡在线配网（写入 Flash · 免重编烧录）」** 中直接修改 Wi-Fi SSID/密码（支持 Broker 填 `auto` 自动发现本机 IP）并重启联网。

浏览器打开 `http://localhost:8080`，确认顶栏显示 `MQTT: 已连接` 与 `普中演示从站 v1 · 在线`
（若数据源显示为 `RS485`，点击 **「板载多维传感 (主通道)」**）：

- **Tab 1（监控总览）**：手电照光敏触发「机柜门开启/强光告警」（`IO10`）、湿手指碰雨滴触发
  「浸水/漏液告警」（`IO13`）、拍手吹气触发「设备异响告警」（`IO9`）、轻触 `TP1` 触发
  「现场人工巡检确认」（`IO7`），观察 4 联灯牌实时变色。
- **Tab 2（温控与功率曲线）**：切换 **「两位式回差 (auto)」**（≥32.0℃ 满转 / ≤26.0℃ 停转）
  或 **「比例调速恒温 (prop)」**（26.0℃ 起每升 1.0℃ 功率增 10%，死区 4%），捏住热敏 `R66`
  观察双轨温度与功率曲线。
- **Tab 3（执行器手调台）**：拖动 `0%–100%` 滑条或点击快捷档位实时调整实体直流风扇转速。
- **Tab 4（RS485 仿真与完整审计）**：按类别筛选查看审计时间线；切回 RS485 模式后可继续演示
  热负载与粘连 `LOCKOUT` 注入。
- **右侧常驻交互终端**：支持 **`串口 AT 直连`**（自动过滤后台刷屏，烧录前点击 **「释放串口」**）
  与 **`MQTT 远程指令`**（支持 `mode prop`、`power 60`、`source thermistor`、`on`、`off`、
  `reset` 或 JSON）。

### 5.2 板端内置 AT Shell 交互调试（PowerShell）

无需依赖 Wi-Fi 或 MQTT，直接使用内置工具通过 CH340 串口交互（需先释放 Web 端或烧录工具占用的串口）：

```powershell
.\.venv\Scripts\Activate.ps1

# 交互模式（自动补齐 CRLF 并过滤 pubTopic 刷屏；支持 /raw、/motor on|off、/help、/quit）
python tools\ops\at_shell.py --port COM8

# 单条命令模式
python tools\ops\at_shell.py --port COM8 --cmd AT+STATUS
```

常用命令与真实返回示例：

- `AT+SHHELP`：列出全部自定义 AT 命令；
- `AT+STATUS`：`+STATUS:ip=192.168.10.121,policy=thermistor,active=thermistor,mode=auto,state=IDLE,coil=0,pwr=0,bypass=0`；
- `AT+READ`：`+READ:T=24.3C(adc=1972) L=120(do=1) TCH=0 SND=1 RAIN=1`；
- `AT+SRC=<thermistor|rs485>` / `AT+MODE=<readonly|auto|prop|manual|reset>` / `AT+PWR=<0..100>` / `AT+TELEM=<0|1>`；
- `AT+NET` / `AT+WIFI=<ssid|off>[,<psk>]` / `AT+MQTT=<ip|auto>[,<port>]` / `AT+NETRST` / `AT+CAL=<adcL,tL_x10,adcH,tH_x10>` / `AT+REBOOT`。

### 5.3 备用路线：RS485 工业总线硬件在环、自动验收与离线回放

准备两个 PowerShell 终端，均先激活 `.\.venv\Scripts\Activate.ps1`（将 `COM11` 替换为本机
USB-RS485 端口号，确认 MAX3485 已按规范接线）：

```powershell
# 终端 1：启动带连续功率热过程模型的 Modbus RTU 从站
python tools\modbus_sim\slave_rtu.py --port COM11 --plant --interactive

# 终端 2：启动 4-Tab Web 运维终端（自动录制审计日志到 logs\ops_*.jsonl）
python tools\ops\web_dashboard.py --host 0.0.0.0 --web-port 8080
```

浏览器打开 `http://localhost:8080`，在 Tab 1 点击 **「RS485 工业总线 (备用)」** 后即可演示
`auto`（≥80℃ 开 / ≤60℃ 关，20℃ 窗口）、`prop`（70℃ 设定、15℃ 比例带）、Tab 3 滑条写
FC06 `0x0003` 与 Tab 4 继电器粘连 `LOCKOUT` 注入（详细契约见 [点位与通信契约](点位与通信契约.md)）。

```powershell
# 1. 实体 RS485 硬件在环自动验收（运行前先关闭终端 1 的 slave_rtu.py 释放 COM 口）
python tools\verify\verify_closed_loop.py --port COM11 --speed 4

# 2. 离线回放某次历史演示日志（无需硬件与 Broker）
python tools\ops\web_dashboard.py --replay logs\ops_YYYYmmdd_HHMMSS.jsonl --web-port 8080

# 3. 无板/无 485 时的备用纯 MQTT 看板演示（不代表实体硬件采集）
python tools\sim\sim_device.py --duration 60 --alarm
```

---

## 第 6 章 Windows 端常见故障排查速查

| 现象 | 常见原因 | 处理方式 |
| :--- | :--- | :--- |
| 激活 `.venv` 报「禁止运行脚本」 | PowerShell 默认执行策略受限 | 执行一次 `Set-ExecutionPolicy -Scope CurrentUser RemoteSigned` 或改用 `cmd` 运行 `activate.bat` |
| `COMx` 打不开 / `PermissionError` | 串口被另一程序占用，或误选了蓝牙虚拟串口 | 先在 Web 右侧点击 **「释放串口」**，并关闭 BurnTool、`at_shell.py` 或串口助手；用 `pyserial-ports -v` 核对 CH340/CH343 端口号 |
| `hb build` 报 `UnicodeDecodeError` | 未打中文 Windows GBK 编码补丁 | 按 4.1 节修改 `src\build\lite\hb\common\utils.py` |
| 编译找不到头文件或路径超限 | SDK 放在桌面/多层中文目录下超过 260 字符 | 将 SDK 移至盘符根目录（如 `D:\hi3861_hdu_iot_application`）后重新 Clean → Build |
| 板端连不上 MQTT `1883` | Mosquitto 未开全网卡监听、服务未启或防火墙拦截 | 核对 `mosquitto.conf` 两行配置、`Get-Service mosquitto`、防火墙 `1883/TCP` 规则与 `app_config.local.h` IP 一致 |
| 扫不到热点、连接失败或反复重启 | 热点为 5GHz，或手机开启了 Wi-Fi 6 / WPA3 混合模式导致旧 SDK 异常 | 切换至纯 **2.4GHz WPA2-PSK** 路由或兼容热点 |
| 风扇起转时温度跳变或低档不转 | 仍运行旧固件（缺 15 ms 消隐或死区映射），或 USB 供电不足 | 重新编译烧录最新固件（已内置 15 ms `PWM5` 消隐与 35%–99% 映射）；更换足额 5V USB 供电 |
| 温度越限告警但风机保持 `OFF` | 板端处于 `readonly` 模式，或曾进 `LOCKOUT` | 在看板切换 `auto` / `prop` 模式（或确认 `app_config.local.h` 中 `APP_CONTROL_ENABLE` 为 `1` 后重编烧录） |

> 后续将原型传感器、板载风扇与本地看板替换为真实工业 PLC/仪表、RS485 继电器与生产级运维平台
> 的改写建议，请参阅 [项目完整部署流程 第 7 章](项目完整部署流程.md#第-7-章-从模拟模块走向现实工业落地的改写建议)。
