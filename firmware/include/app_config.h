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

#endif
