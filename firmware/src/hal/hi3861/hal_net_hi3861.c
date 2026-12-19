/*
 * Copyright (c) 2026 HDU IoT Application Project
 * Licensed under the Apache License, Version 2.0 (the "License");
 */

#include <stdio.h>
#include <string.h>

#include "lwip/sockets.h"

#include "hal_net.h"
#include "app_config.h"
#include "bsp_mqtt.h"
#include "bsp_wifi.h"

#define WIFI_CONNECT_RETRY 3
#define MQTT_POLL_MAX_PKTS 4

/* 普中 bsp_mqtt.c 导出的底层 TCP 套接字，用于非阻塞 select 检测下行报文。 */
extern int g_tcp_socket_fd;

/* 缓存连接成功后的板端 IP 与最近一次 MQTT 配置，供重连使用。 */
static char g_wifiIp[20] = "0.0.0.0";
static HalNetConfig g_netCfg;
static HalNet_CmdHandler g_cmdHandler = NULL;
static int g_mqttConnected = 0;

/* 普中 BSP 回调适配层：转发到统一的 HalNet_CmdHandler。 */
static int8_t Hi3861_SubCallback(unsigned char *topic, unsigned char *payload)
{
    if (g_cmdHandler != NULL && topic != NULL && payload != NULL) {
        g_cmdHandler((const char *)topic, (const char *)payload);
    }
    return 0;
}

/* 建立 TCP 连接、完成 MQTT 握手并订阅下行主题；返回 0 成功。 */
static int Hi3861_MqttConnect(void)
{
    if (MQTTClient_connectServer(g_netCfg.broker_ip, g_netCfg.broker_port) != 0) {
        return -1;
    }
    if (MQTTClient_init((char *)g_netCfg.client_id,
                        (char *)g_netCfg.username,
                        (char *)g_netCfg.password) != 0) {
        return -1;
    }
    if (g_netCfg.cmd_topic != NULL && g_netCfg.cmd_topic[0] != '\0') {
        p_MQTTClient_sub_callback = Hi3861_SubCallback;
        (void)MQTTClient_subscribe((char *)g_netCfg.cmd_topic);
    }
    g_mqttConnected = 1;
    return 0;
}

int HalNet_ConnectWifi(void)
{
    int i;
    for (i = 1; i <= WIFI_CONNECT_RETRY; i++) {
        if (WiFi_connectHotspots(APP_WIFI_SSID, APP_WIFI_PASSWORD) == WIFI_SUCCESS) {
            (void)snprintf(g_wifiIp, sizeof(g_wifiIp), "%s", WiFi_GetLocalIP());
            printf("[project] wifi connected, ip=%s\r\n", g_wifiIp);
            return 0;
        }
        printf("[project] wifi connect failed, retry %d/%d\r\n", i, WIFI_CONNECT_RETRY);
    }
    return -1;
}

const char *HalNet_GetIp(void)
{
    return g_wifiIp;
}

int HalNet_MqttInit(const HalNetConfig *cfg, HalNet_CmdHandler on_cmd)
{
    if (cfg == NULL) {
        return -1;
    }
    g_netCfg = *cfg;
    g_cmdHandler = on_cmd;
    return Hi3861_MqttConnect();
}

int HalNet_MqttPublish(const char *topic, const char *payload)
{
    int len = (int)strlen(payload);

    if (MQTTClient_pub((char *)topic, (unsigned char *)payload, len) == 0) {
        return 0;
    }
    g_mqttConnected = 0;
    (void)MQTTClient_unConnectServer();
    if (Hi3861_MqttConnect() != 0) {
        return -1;
    }
    return MQTTClient_pub((char *)topic, (unsigned char *)payload, len);
}

void HalNet_MqttPoll(uint32_t timeout_ms)
{
    int i;

    /* LiteOS-M lwIP 首个分配的 TCP socket fd 通常为 0，故仅判断 < 0 与连接标志。 */
    if (!g_mqttConnected || g_tcp_socket_fd < 0) {
        return;
    }

    for (i = 0; i < MQTT_POLL_MAX_PKTS; i++) {
        fd_set rfds;
        struct timeval tv;
        uint32_t wait_ms = (i == 0) ? timeout_ms : 0;

        FD_ZERO(&rfds);
        FD_SET(g_tcp_socket_fd, &rfds);
        tv.tv_sec = (long)(wait_ms / 1000U);
        tv.tv_usec = (long)((wait_ms % 1000U) * 1000U);

        if (select(g_tcp_socket_fd + 1, &rfds, NULL, NULL, &tv) <= 0) {
            break;
        }
        (void)MQTTClient_sub();
    }
}
