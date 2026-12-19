/*
 * Copyright (c) 2026 HDU IoT Application Project
 * Licensed under the Apache License, Version 2.0 (the "License");
 */

#ifndef HAL_NET_H
#define HAL_NET_H

#include <stdint.h>

/* 下行命令回调：收到订阅主题消息时触发。 */
typedef void (*HalNet_CmdHandler)(const char *topic, const char *payload);

/* MQTT 运行期配置。 */
typedef struct {
    const char *broker_ip;
    uint16_t broker_port;
    const char *client_id;
    const char *username;
    const char *password;
    const char *cmd_topic;
} HalNetConfig;

/* 连接底层网络（Hi3861 连 Wi-Fi STA；Linux 直接就绪）；返回 0 成功。 */
int HalNet_ConnectWifi(void);

/* 返回当前设备 IP 字符串（只读指针）。 */
const char *HalNet_GetIp(void);

/* 初始化 MQTT 客户端并订阅下行命令主题；返回 0 成功。 */
int HalNet_MqttInit(const HalNetConfig *cfg, HalNet_CmdHandler on_cmd);

/* 向指定主题发布文本负载（QoS 0），断线时自动重连一次；返回 0 成功。 */
int HalNet_MqttPublish(const char *topic, const char *payload);

/* 在 timeout_ms 内轮询一次 MQTT 下行消息并触发回调（同时维护心跳保活）。 */
void HalNet_MqttPoll(uint32_t timeout_ms);

#endif
