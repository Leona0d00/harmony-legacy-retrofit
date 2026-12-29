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

/* 加载持久化的联网配置并输出生效的 Broker 地址与端口（POSIX 保持原值）。返回 0 成功。 */
int HalNet_LoadNetConfig(char *broker_ip, int ip_len, uint16_t *broker_port);

/* 将 Wi-Fi SSID 与密码写入板载 Flash 持久化（重启后生效）。返回 0 成功。 */
int HalNet_SaveWifiConfig(const char *ssid, const char *psk);

/* 将 MQTT Broker 地址（支持 "auto"）与端口写入板载 Flash 持久化。返回 0 成功。 */
int HalNet_SaveMqttConfig(const char *broker_ip, uint16_t broker_port);

/* 清除板载 Flash 联网配置覆盖，恢复为编译期默认配置。返回 0 成功。 */
int HalNet_ResetNetConfig(void);

/* 格式化当前生效的联网配置摘要（密码脱敏）写入 `buf`。返回 0 成功。 */
int HalNet_FormatNetConfig(char *buf, int buf_len);

/* 通过局域网 UDP 广播探测运行看板的主机 Broker IP 与端口。返回 0 成功。 */
int HalNet_DiscoverBroker(char *out_ip, int ip_len,
                          uint16_t *out_port, uint32_t timeout_ms);

/* 连接底层网络（Hi3861 连 Wi-Fi STA；Linux 直接就绪）；返回 0 成功。 */
int HalNet_ConnectWifi(void);

/* 返回当前设备 IP 字符串（只读指针）。 */
const char *HalNet_GetIp(void);

/* 初始化 MQTT 客户端并订阅下行命令主题；返回 0 成功。 */
int HalNet_MqttInit(const HalNetConfig *cfg, HalNet_CmdHandler on_cmd);

/* 向指定主题发布文本负载（QoS 0），断网时快速返回、断线时节流重连。返回 0 成功。 */
int HalNet_MqttPublish(const char *topic, const char *payload);

/* 在 timeout_ms 内轮询一次 MQTT 下行消息并触发回调（同时维护心跳保活）。 */
void HalNet_MqttPoll(uint32_t timeout_ms);

#endif
