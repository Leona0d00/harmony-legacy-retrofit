/**
 * @file    app_config.h
 * @brief   系统默认参数（Wi-Fi / MQTT / RS485 / 控制开关）。
 *          若存在本地 app_config.local.h，则优先使用其中覆盖值；公开仓库不含真实密码。
 */

#ifndef APP_CONFIG_H
#define APP_CONFIG_H

#if defined(__has_include)
#if __has_include("app_config.local.h")
#include "app_config.local.h"
#endif
#endif

/* 设备适配选择：启用其一（新增设备：复制 profiles/profile_template.c 并在此添加宏） */
#ifndef APP_PROFILE_DEMO
#define APP_PROFILE_DEMO        1
#endif

/* RS485 传输参数（Hi3861 使用 UART1: IO0/IO1；Linux POSIX 后端由 --port 指定设备） */
#ifndef APP_RS485_BAUDRATE
#define APP_RS485_BAUDRATE      9600
#endif

#ifndef APP_POSIX_SERIAL_PORT
#define APP_POSIX_SERIAL_PORT   "/tmp/ttyV1"
#endif

/* Hi3861 RS485 收发方向控制：EN 高电平=发送（MAX3485 手动方向模块，EN 接 IO8） */
#ifdef __LITEOS_M__
#ifndef APP_RS485_DE_PIN
#define APP_RS485_DE_PIN        HI_IO_NAME_GPIO_8
#define APP_RS485_DE_GPIO_FUN   HI_IO_FUNC_GPIO_8_GPIO
#endif
#endif

/* 本地热敏传感器模块（普中 CN18）引脚与校准参数：AO=GPIO11(ADC5), DO=GPIO7 */
#ifdef __LITEOS_M__
#ifndef APP_THERM_AO_PIN
#define APP_THERM_AO_PIN            HI_IO_NAME_GPIO_11
#define APP_THERM_ADC_CHANNEL       HI_ADC_CHANNEL_5
#endif
#ifndef APP_THERM_DO_PIN
#define APP_THERM_DO_PIN            HI_IO_NAME_GPIO_7
#define APP_THERM_DO_GPIO_FUN       HI_IO_FUNC_GPIO_7_GPIO
#endif
#endif

/* 热敏模块在位检测 ADC 有效区间与 3.3V 满轨基准（由实板实测标定） */
#ifndef APP_THERM_VALID_MIN_ADC
#define APP_THERM_VALID_MIN_ADC     50
#endif
#ifndef APP_THERM_VALID_MAX_ADC
#define APP_THERM_VALID_MAX_ADC     2165
#endif
#ifndef APP_THERM_FULL_3V3_ADC
#define APP_THERM_FULL_3V3_ADC      2172
#endif

/* 热敏两点校准参数（室温 20.0℃ 对应 2063；手指升温 33.0℃ 对应 1788，单位 0.1℃） */
#ifndef APP_THERM_CAL_ADC_LOW
#define APP_THERM_CAL_ADC_LOW       2063
#endif
#ifndef APP_THERM_CAL_TEMP_LOW_X10
#define APP_THERM_CAL_TEMP_LOW_X10  200
#endif
#ifndef APP_THERM_CAL_ADC_HIGH
#define APP_THERM_CAL_ADC_HIGH      1788
#endif
#ifndef APP_THERM_CAL_TEMP_HIGH_X10
#define APP_THERM_CAL_TEMP_HIGH_X10 330
#endif

/* 热敏模式温度告警阈值（0.1℃ 单位，默认 32.0℃，便于桌面热源演示） */
#ifndef APP_THERM_ALARM_MAX_X10
#define APP_THERM_ALARM_MAX_X10     320
#endif

/* Wi-Fi 默认占位（请复制到 app_config.local.h 填写实际 2.4GHz 热点） */
#ifndef APP_WIFI_SSID
#define APP_WIFI_SSID           "YOUR_2_4G_WIFI_SSID"
#endif
#ifndef APP_WIFI_PASSWORD
#define APP_WIFI_PASSWORD       "YOUR_WIFI_PASSWORD"
#endif

/* MQTT 默认配置 */
#ifndef APP_MQTT_BROKER_IP
#define APP_MQTT_BROKER_IP      "127.0.0.1"
#endif
#ifndef APP_MQTT_BROKER_PORT
#define APP_MQTT_BROKER_PORT    1883
#endif
#ifndef APP_MQTT_CLIENT_ID
#define APP_MQTT_CLIENT_ID      "hi3861_gw_01"
#endif
#ifndef APP_MQTT_USERNAME
#define APP_MQTT_USERNAME       "hi3861"
#endif
#ifndef APP_MQTT_PASSWORD
#define APP_MQTT_PASSWORD       "hi3861"
#endif
#ifndef APP_MQTT_TOPIC_REPORT
#define APP_MQTT_TOPIC_REPORT   "iot/dev01/report"
#endif
#ifndef APP_MQTT_TOPIC_ALARM
#define APP_MQTT_TOPIC_ALARM    "iot/dev01/alarm"
#endif
#ifndef APP_MQTT_TOPIC_ACTION
#define APP_MQTT_TOPIC_ACTION   "iot/dev01/action"
#endif
#ifndef APP_MQTT_TOPIC_CMD
#define APP_MQTT_TOPIC_CMD      "iot/dev01/cmd"
#endif

/* 自动闭环执行开关：默认 0（只读安全边界），演示/验收时置 1 或由下行命令切换 */
#ifndef APP_CONTROL_ENABLE
#define APP_CONTROL_ENABLE      0
#endif

/* 周期心跳（秒）：供运维系统判定在线与 MQTT 保活；0 表示关闭 */
#ifndef APP_HEARTBEAT_S
#define APP_HEARTBEAT_S         15
#endif

/* COM 口轻量 AT 命令交互 Shell 开关（仅 Hi3861 生效）：1 启用，0 关闭 */
#ifndef APP_AT_SHELL_ENABLE
#define APP_AT_SHELL_ENABLE     1
#endif

/* 局域网 UDP 自动发现看板主机（MQTT Broker）端口 */
#ifndef APP_DISCOVER_UDP_PORT
#define APP_DISCOVER_UDP_PORT   18830
#endif

/* UART0 串口遥测镜像默认开关：默认 0，由看板串口模式经 AT+TELEM=1 按需开启 */
#ifndef APP_SERIAL_TELEM_DEFAULT
#define APP_SERIAL_TELEM_DEFAULT 0
#endif

/* 串口直连模式下的本地传感高频刷新周期（毫秒，默认 500ms = 2Hz） */
#ifndef APP_SERIAL_POLL_MS
#define APP_SERIAL_POLL_MS       500
#endif

#endif
