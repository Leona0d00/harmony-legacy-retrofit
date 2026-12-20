# Windows 端完整部署流程（环境搭建 · 编译烧录 · 硬件在环演示）

本文档提供纯 Windows 宿主机下的端到端部署、固件编译烧录、Web 运维看板闭环演示与自动验收指南。如需在 **Linux 或 WSL2** 下部署（含零硬件 `socat` + Linux 原生 C 固件闭环），请参阅 [项目完整部署流程](项目完整部署流程.md)。

---

## 第 1 章 部署总览、能力边界与端口规划

### 1.1 纯 Windows 能力边界

| 能力 | 纯 Windows 支持情况 | 说明 |
| :--- | :--- | :--- |
| **Hi3861 固件编译与烧录** | 完整支持 | DevEco Device Tool 3.1.0.400 / `hb build` + `BurnTool.exe` 或内置 `hiburn.py` |
| **物理 Hi3861 硬件在环（HIL）** | 完整支持 | USB-RS485（`COMx`）⇄ MAX3485 ⇄ Hi3861 ⇄ Wi-Fi/MQTT ⇄ Web 运维看板 |
| **一阶连续功率热模型与多模式闭环** | 完整支持 | 支持 `readonly` / `auto`（20℃ 回差）/ `prop`（比例调速恒温）/ `manual` 与故障注入 |
| **一键自动闭环验收** | 完整支持 | `verify_closed_loop.py --port COMx`（实体板卡在环） |
| **无硬件备用演示** | 部分支持 | 可用 `tools\sim\sim_device.py` 纯 MQTT 模拟看板数据；依赖 Linux `termios`/`socat` 的原生 C 固件 `retrofit_node` 需在 Linux/WSL2 下运行 |

### 1.2 端口与串口规划

| 端口 / 设备 | 用途 | 监听范围 / 设备名 | 冲突与防火墙注意事项 |
| :--- | :--- | :--- | :--- |
| `1883/TCP` | Mosquitto MQTT Broker | `0.0.0.0:1883` | Mosquitto 2.x 默认仅监听本机且禁匿名，须显式开启全网卡监听并在 Windows 防火墙放行 `1883/TCP` 入站；若本机同时装有 WSL2 `mirrored` 模式，切勿与 WSL Mosquitto 同时监听 1883 |
| `8080/TCP` | Web 运维看板（`--web-port` 可改） | `0.0.0.0:8080` | 端口冲突时用 `--web-port 8088`；局域网访问需放行入站防火墙 |
| `COMx`（CH340） | Hi3861 烧录与 UART0 日志 | 如 `COM8`（按设备管理器复核） | 烧录工具与串口日志监视器不可同时打开同一端口 |
| `COMx`（CH343） | USB-RS485 Modbus RTU 总线 | 如 `COM11`（按设备管理器复核） | 常驻 `slave_rtu.py` 与自动验收脚本互斥，不可同时打开 |
| 蓝牙虚拟串口 | `BTHENUM` 蓝牙端口 | 如 `COM3` / `COM5` | **不可**用于 RS485 或固件烧录 |

---

## 第 2 章 前置环境与依赖搭建

### 2.1 Python 3.8 / 3.9 与项目专属虚拟环境

DevEco Device Tool 3.1.0.400 与旧版 `hb` 硬性要求 **官方 Python 3.8 或 3.9（64-bit，勿使用 Anaconda）**，安装时勾选 `Add Python to PATH`。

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

1. 安装 Windows 版 [Eclipse Mosquitto](https://mosquitto.org/download/)（默认路径 `C:\Program Files\mosquitto`）。
2. 以管理员身份编辑 `C:\Program Files\mosquitto\mosquitto.conf`，在文件末尾追加两行（允许局域网设备免密接入；生产安全加固见 [项目完整部署流程 §7.3](项目完整部署流程.md#73-替换匿名本地-broker-与内存看板--生产级运维平台)）：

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

4. 确认本机在 2.4GHz 热点/局域网下的 IPv4 地址（供板端连接 Broker）：

   ```powershell
   ipconfig
   ```

### 2.3 本地私有配置初始化（脱敏隔离）

本地私有配置均已加入 `.gitignore`，不会提交到公开仓库：

```powershell
Copy-Item tools\config.example.yaml tools\config.local.yaml
Copy-Item firmware\include\app_config.example.h firmware\include\app_config.local.h
```

1. 编辑 `tools\config.local.yaml`：将 `serial.port` 改为本机 USB-RS485 的 `COMx`（如 `COM11`），将 `mqtt.broker` 改为 `127.0.0.1` 或本机局域网 IP。
2. 编辑 `firmware\include\app_config.local.h`：填写 **2.4GHz** Wi-Fi 热点名称、密码、本机局域网 IP（作为 `APP_MQTT_BROKER_IP`）；闭环演示时将 `APP_CONTROL_ENABLE` 设为 `1`（默认 `0` 为只读安全边界）。

### 2.4 开发工具、SDK 短路径与串口驱动

1. **VS Code + DevEco Device Tool 3.1.0.400**：安装 VS Code（建议装 `C/C++`、`GN`、`CodeLLDB` 插件）及 DevEco Device Tool 3.1.0.400，安装路径不含中文与空格。
2. **SDK 与编译器放盘符根目录**：由于 Windows 存在 **260 字符路径上限**，必须将 Hi3861 SDK 与 `DevTools_Hi3861V100_v1.0` 解压到盘符根目录：
   - SDK：`D:\hi3861_hdu_iot_application`
   - 工具链：`D:\DevTools_Hi3861V100_v1.0`
3. **CH340 / CH343 串口驱动**：插入开发板与 USB-RS485 转换器，若设备管理器出现黄色感叹号，运行厂商资料中的 `CH341SER\SETUP.EXE` 安装驱动。

---

## 第 3 章 硬件连接与 Windows 串口辨析

### 3.1 板端硬件接线

Hi3861 P1 排针 ↔ MAX3485 ↔ USB-RS485 的完整接线表与安全注意事项直接参见 [项目完整部署流程 §3.1](项目完整部署流程.md#31-板端硬件接线普中-hi3861--max3485) 与 [普中-Hi3861开发板原理（部分）](普中-Hi3861开发板原理（部分）.md)。

### 3.2 在 Windows 中精确识别两路串口

硬件接好后，打开 **设备管理器 → 端口（COM 和 LPT）**，或在已激活 `.venv` 的终端运行：

```powershell
pyserial-ports -v
```

按芯片名称与 VID/PID 区分两路串口（严禁误用蓝牙虚拟串口）：

| 设备管理器显示名称 | 芯片 | 用途 | 对应参数 |
| :--- | :--- | :--- | :--- |
| `USB-SERIAL CH340 (COMx)` | 板载 CH340C | 固件烧录（921600）与 UART0 运行日志（115200） | `BurnTool.exe` / `hiburn.py --port COMx` |
| `USB-Enhanced-SERIAL CH343 (COMx)`（或 FT232/CP2102） | USB-RS485 转换器 | Modbus RTU 业务总线（9600 8N1） | `tools\config.local.yaml` 的 `serial.port` 或 `--port COMx` |
| `标准蓝牙串行链接 (COMx)` | 蓝牙虚拟串口 | **不可使用** | 跳过 |

如仍不确定，可拔掉 USB-RS485 后再重新运行 `pyserial-ports -v`，消失又重现的那个 `COMx` 即为 RS485 总线串口。

---

## 第 4 章 Hi3861 固件接入、编译与烧录

### 4.1 中文 Windows 必做：修复 `hb` GBK 编码崩溃

中文 Windows 控制台默认 GBK 编码会导致旧版 `hb` 读取构建输出时报 `UnicodeDecodeError` 并误判编译失败。打开 `D:\hi3861_hdu_iot_application\src\build\lite\hb\common\utils.py`：

- 为 `Popen(...)` 补充 `errors='ignore'`；
- 为 `get_failed_log` 中的两处 `open(...)` 补充 `errors='replace'`。

### 4.2 接入编译目标与确认产品名

编辑 `D:\hi3861_hdu_iot_application\src\applications\sample\wifi-iot\app\BUILD.gn`，将 `features` 切换为本项目固件目标：

```gn
lite_component("app") {
    features = [
        # "//vendor/pzkj/pz_hi3861/demo:demo",
        "//project/firmware:project",
    ]
}
```

> 编译产品目标固定为 **`wifiiot_hispark_pegasus`**（`vendor\pzkj\pz_hi3861\` 仅提供板级 BSP 与例程，不存在名为 `pz_hi3861` 的构建产品）。

### 4.3 编译固件

在 VS Code DevEco Device Tool 中导入 `D:\hi3861_hdu_iot_application`（SOC 选 `HI3861`、开发板选 `hi3861`、框架选 `hb`，工程配置中 `compiler_bin_path` 指向 `D:\DevTools_Hi3861V100_v1.0`），依次点击 **Clean → Build**（或命令行在 `src\` 目录执行 `hb build -f`）。

编译成功后生成全量烧录文件：
`D:\hi3861_hdu_iot_application\src\out\hispark_pegasus\wifiiot_hispark_pegasus\Hi3861_wifiiot_app_allinone.bin`。

### 4.4 固件烧录（两种方式任选）

#### 方式 A：`BurnTool.exe` / `HiBurn.exe` 图形烧录（推荐）

1. 打开 `D:\DevTools_Hi3861V100_v1.0\burntool\BurnTool.exe`（或 `HiBurn.exe`）。
2. 选择板载 CH340 对应的 `COMx`，点击 `Setting → Com settings`，将波特率设为 `921600`（8N1）。
3. 点击 `Select file`，选中 `Hi3861_wifiiot_app_allinone.bin`。
4. 勾选 `Auto burn` → 点击 `Connect`（输出框显示 `Connecting...`）→ **按一次开发板 RST 复位键**开始烧录。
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

使用 `.venv` 自带的 `pyserial-miniterm` 打开 CH340 日志串口（退出按 `Ctrl+]`），再按一次开发板 **RST** 键：

```powershell
pyserial-miniterm COM8 115200
```

确认出现以下日志即表示板端已正常运行：
- `[project] device=普中演示从站 v1 protocol=modbus-rtu points=3 actuators=1 ...`
- `[project] wifi connected, ip=...`
- `[project] boot report sent: ...`

---

## 第 5 章 完整演示与自动验收流程（PowerShell）

### 5.1 启动前 5 项核对

1. MAX3485 与 USB-RS485 已按规范接线；
2. `app_config.local.h` 已填当前 2.4GHz Wi-Fi 与本机局域网 IP（闭环演示建议设 `APP_CONTROL_ENABLE 1`）并已烧录；
3. Windows `mosquitto` 服务正在运行且防火墙已放行 `1883/TCP`；
4. USB-RS485 对应的 `COMx` 未被其他串口工具占用；
5. 板端串口日志已确认 Wi-Fi 与 MQTT 上线。

### 5.2 启动从站与本地 Web 运维看板

准备两个 PowerShell 终端，均先进入项目目录并激活 `.\.venv\Scripts\Activate.ps1`（将下方 `COM11` 替换为本机实际 USB-RS485 串口号）：

```powershell
# 终端 1：启动带连续功率热过程模型的 Modbus RTU 从站
python tools\modbus_sim\slave_rtu.py --port COM11 --plant --interactive

# 终端 2：启动本地 Web 运维看板（自动录制审计日志到 logs\ops_*.jsonl）
python tools\ops\web_dashboard.py --host 0.0.0.0 --web-port 8080
```

浏览器打开 `http://localhost:8080`，即可完整演示 4 项核心能力（详细契约见 [点位与通信契约](点位与通信契约.md)）：

1. **两位式 20℃ 回差闭环（`auto` 模式）**：点击 **「两位式回差 (auto · 20℃)」** → **「注入热负载（从 78℃ 升温）」**（可点 **「仿真 4x 倍速」**），观察温度 ≥ 80.0℃ 自动开风机（100%）、蓝底降温曲线回落至 ≤ 60.0℃ 自动关断（0%）。
2. **比例调速恒温闭环（`prop` 模式）**：点击 **「比例调速恒温 (prop)」** 并保持热负载，观察实时输出功率条按超温差值平滑调节（设定 70.0℃、比例带 15.0℃），温度最终平稳维持在 75℃ 附近、风机稳定输出约 33% 功率。
3. **继电器粘连故障保护（`LOCKOUT`）**：点击 **「注入：继电器粘连 (LOCKOUT)」** + 升温，观察固件写后回读不一致重试后进入 `LOCKOUT` 锁定态并标红审计事件。
4. **恢复与手动干预**：点击 **「重置仿真与故障」** 与 **「解除锁定 (reset)」**，可切换 **「手动模式 (manual)」** 或 **「只读模式 (readonly)」**。

### 5.3 一键自动闭环验收、离线回放与无硬件备用演示

```powershell
# 1. 实体硬件在环自动验收（运行前先关闭终端 1 的 slave_rtu.py 释放 COM 口）
python tools\verify\verify_closed_loop.py --port COM11 --speed 4

# 2. 离线回放某次历史演示日志（无需硬件与 Broker）
python tools\ops\web_dashboard.py --replay logs\ops_YYYYmmdd_HHMMSS.jsonl --web-port 8080

# 3. 无板/无 485 时的备用纯 MQTT 看板演示（不代表实体 RS485 采集）
python tools\sim\sim_device.py --duration 60 --alarm
```

---

## 第 6 章 Windows 端常见故障排查速查

| 现象 | 常见原因 | 处理方式 |
| :--- | :--- | :--- |
| 激活 `.venv` 报「禁止运行脚本」 | PowerShell 默认执行策略受限 | 执行一次 `Set-ExecutionPolicy -Scope CurrentUser RemoteSigned` 或改用 `cmd` 运行 `activate.bat` |
| `COMx` 打不开 / `PermissionError` | 串口被另一程序占用，或误选了蓝牙虚拟串口 | 关闭 BurnTool、串口助手与多余的 `slave_rtu.py`；用 `pyserial-ports -v` 核对 CH340/CH343 端口号 |
| `hb build` 报 `UnicodeDecodeError` | 未打中文 Windows GBK 编码补丁 | 按 4.1 节修改 `src\build\lite\hb\common\utils.py` |
| 编译莫名找不到头文件或路径超限 | SDK 放在桌面/多层中文目录下超过 260 字符 | 将 SDK 移至盘符根目录（如 `D:\hi3861_hdu_iot_application`）后重新 Clean → Build |
| 板端连不上 MQTT 1883 | Mosquitto 未开全网卡监听、服务未启或防火墙拦截 | 核对 `mosquitto.conf` 两行配置、`Get-Service mosquitto`、防火墙 `1883/TCP` 规则与 `app_config.local.h` IP 一致 |
| Hi3861 扫不到热点 | 热点为 5GHz 频段 | 切换至 **2.4GHz** 热点 |
| 温度越限告警但风机保持 OFF | 板端处于 `readonly` 模式，或曾进 `LOCKOUT` | 在看板点击切换 `auto` / `prop` 模式（或确认 `app_config.local.h` 中 `APP_CONTROL_ENABLE` 为 `1` 后重编烧录） |

> 后续将模拟从站、虚拟执行器与本地看板替换为真实工业 PLC/仪表、RS485 继电器与生产级运维平台的改写建议，请参阅 [项目完整部署流程 第 7 章](项目完整部署流程.md#第-7-章-从模拟模块走向现实工业落地的改写建议)。
