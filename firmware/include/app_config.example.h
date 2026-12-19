/**
 * @file    app_config.example.h
 * @brief   本地私有配置模板：复制为 app_config.local.h 后填写实际 Wi-Fi 与 Broker 参数。
 *          app_config.local.h 已加入 .gitignore，不会提交到公开仓库。
 */

#ifndef APP_CONFIG_LOCAL_H
#define APP_CONFIG_LOCAL_H

/* 2.4GHz Wi-Fi 热点参数（Hi3861 仅支持 2.4GHz） */
#define APP_WIFI_SSID           "iroha"
#define APP_WIFI_PASSWORD       "0d000721"

/* MQTT Broker 地址（局域网 IP；Linux POSIX 后端默认 127.0.0.1） */
#define APP_MQTT_BROKER_IP      "192.168.1.100"
#define APP_MQTT_BROKER_PORT    1883

/* 默认关闭自动写执行器（安全边界）；联调/验收时设为 1 */
#define APP_CONTROL_ENABLE      0

#endif
