/*
 * Copyright (c) 2026 HDU IoT Application Project
 * Licensed under the Apache License, Version 2.0 (the "License");
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "kv_store.h"

#include "hal_net.h"
#include "hal_time.h"
#include "app_config.h"
#include "bsp_mqtt.h"
#include "bsp_wifi.h"

/* 普中 bsp_wifi.c 单次连接超时已达 15s，设为 1 次避免无网时开机阻塞 45s。 */
#define WIFI_CONNECT_RETRY       1
#define MQTT_POLL_MAX_PKTS       4
#define MQTT_RECONNECT_GAP_MS    10000U
#define DISCOVER_PROBE_MSG       "RETROFIT_DISCOVER?"
#define DISCOVER_REPLY_PREFIX    "RETROFIT_BROKER:"

#define KV_KEY_WIFI_SSID         "wifi_ssid"
#define KV_KEY_WIFI_PSK          "wifi_psk"
#define KV_KEY_MQTT_IP           "mqtt_ip"
#define KV_KEY_MQTT_PORT         "mqtt_port"

/* 普中 bsp_mqtt.c 导出的底层 TCP 套接字，用于非阻塞 select 检测下行报文。 */
extern int g_tcp_socket_fd;

/* 运行期联网配置缓存（优先由 Flash KV 加载，缺省回退至 app_config.h 编译宏）。 */
static char g_wifiSsid[64] = APP_WIFI_SSID;
static char g_wifiPsk[64]  = APP_WIFI_PASSWORD;
static char g_brokerIp[64] = APP_MQTT_BROKER_IP;
static uint16_t g_brokerPort = APP_MQTT_BROKER_PORT;
static int g_cfgFromFlash = 0;

/* 缓存连接成功后的板端 IP、Wi-Fi/MQTT 状态与断线重连节流时间戳。 */
static char g_wifiIp[20] = "0.0.0.0";
static HalNetConfig g_netCfg;
static HalNet_CmdHandler g_cmdHandler = NULL;
static int g_wifiConnected = 0;
static int g_mqttConnected = 0;
static uint32_t g_lastReconnectMs = 0;

/* 普中 BSP 回调适配层：转发到统一的 HalNet_CmdHandler。 */
static int8_t Hi3861_SubCallback(unsigned char *topic, unsigned char *payload)
{
    if (g_cmdHandler != NULL && topic != NULL && payload != NULL) {
        g_cmdHandler((const char *)topic, (const char *)payload);
    }
    return 0;
}

/* 判断字符串是否表示自动发现模式（空或 "auto"）。 */
static int IsAutoBroker(const char *ip)
{
    return (ip == NULL || ip[0] == '\0' || strcmp(ip, "auto") == 0);
}

/* 建立 TCP 连接、完成 MQTT 握手并订阅下行主题；返回 0 成功。 */
static int Hi3861_MqttConnect(void)
{
    if (!g_wifiConnected || IsAutoBroker(g_brokerIp)) {
        return -1;
    }
    if (MQTTClient_connectServer(g_brokerIp, g_brokerPort) != 0) {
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

int HalNet_LoadNetConfig(char *broker_ip, int ip_len, uint16_t *broker_port)
{
    char tmp[64];

    (void)snprintf(g_wifiSsid, sizeof(g_wifiSsid), "%s", APP_WIFI_SSID);
    (void)snprintf(g_wifiPsk, sizeof(g_wifiPsk), "%s", APP_WIFI_PASSWORD);
    (void)snprintf(g_brokerIp, sizeof(g_brokerIp), "%s", APP_MQTT_BROKER_IP);
    g_brokerPort = APP_MQTT_BROKER_PORT;
    g_cfgFromFlash = 0;

    if (UtilsGetValue(KV_KEY_WIFI_SSID, tmp, sizeof(tmp)) > 0 && tmp[0] != '\0') {
        (void)snprintf(g_wifiSsid, sizeof(g_wifiSsid), "%s", tmp);
        g_cfgFromFlash = 1;
    }
    if (UtilsGetValue(KV_KEY_WIFI_PSK, tmp, sizeof(tmp)) >= 0) {
        (void)snprintf(g_wifiPsk, sizeof(g_wifiPsk), "%s", tmp);
        g_cfgFromFlash = 1;
    }
    if (UtilsGetValue(KV_KEY_MQTT_IP, tmp, sizeof(tmp)) > 0 && tmp[0] != '\0') {
        (void)snprintf(g_brokerIp, sizeof(g_brokerIp), "%s", tmp);
        g_cfgFromFlash = 1;
    }
    if (UtilsGetValue(KV_KEY_MQTT_PORT, tmp, sizeof(tmp)) > 0) {
        int port = atoi(tmp);
        if (port > 0 && port <= 65535) {
            g_brokerPort = (uint16_t)port;
            g_cfgFromFlash = 1;
        }
    }

    if (broker_ip != NULL && ip_len > 0) {
        (void)snprintf(broker_ip, (size_t)ip_len, "%s", g_brokerIp);
    }
    if (broker_port != NULL) {
        *broker_port = g_brokerPort;
    }
    printf("[project] net cfg (%s): ssid=%s broker=%s:%u\r\n",
           g_cfgFromFlash ? "flash" : "default",
           g_wifiSsid, g_brokerIp, (unsigned int)g_brokerPort);
    return 0;
}

int HalNet_SaveWifiConfig(const char *ssid, const char *psk)
{
    const char *safe_psk = (psk != NULL) ? psk : "";

    if (ssid == NULL || ssid[0] == '\0' || strlen(ssid) >= sizeof(g_wifiSsid) ||
        strlen(safe_psk) >= sizeof(g_wifiPsk)) {
        return -1;
    }
    if (UtilsSetValue(KV_KEY_WIFI_SSID, ssid) != 0) {
        return -1;
    }
    if (UtilsSetValue(KV_KEY_WIFI_PSK, safe_psk) != 0) {
        return -1;
    }
    (void)snprintf(g_wifiSsid, sizeof(g_wifiSsid), "%s", ssid);
    (void)snprintf(g_wifiPsk, sizeof(g_wifiPsk), "%s", safe_psk);
    g_cfgFromFlash = 1;
    return 0;
}

int HalNet_SaveMqttConfig(const char *broker_ip, uint16_t broker_port)
{
    char port_str[12];
    uint16_t port = (broker_port > 0U) ? broker_port : (uint16_t)APP_MQTT_BROKER_PORT;

    if (broker_ip == NULL || broker_ip[0] == '\0' || strlen(broker_ip) >= sizeof(g_brokerIp)) {
        return -1;
    }
    (void)snprintf(port_str, sizeof(port_str), "%u", (unsigned int)port);
    if (UtilsSetValue(KV_KEY_MQTT_IP, broker_ip) != 0 ||
        UtilsSetValue(KV_KEY_MQTT_PORT, port_str) != 0) {
        return -1;
    }
    (void)snprintf(g_brokerIp, sizeof(g_brokerIp), "%s", broker_ip);
    g_brokerPort = port;
    g_cfgFromFlash = 1;
    return 0;
}

int HalNet_ResetNetConfig(void)
{
    (void)UtilsDeleteValue(KV_KEY_WIFI_SSID);
    (void)UtilsDeleteValue(KV_KEY_WIFI_PSK);
    (void)UtilsDeleteValue(KV_KEY_MQTT_IP);
    (void)UtilsDeleteValue(KV_KEY_MQTT_PORT);
    return HalNet_LoadNetConfig(NULL, 0, NULL);
}

int HalNet_FormatNetConfig(char *buf, int buf_len)
{
    if (buf == NULL || buf_len <= 0) {
        return -1;
    }
    (void)snprintf(buf, (size_t)buf_len,
                   "ssid=%s,psk=%s,broker=%s:%u,src=%s",
                   g_wifiSsid,
                   (g_wifiPsk[0] != '\0') ? "***" : "(none)",
                   g_brokerIp,
                   (unsigned int)g_brokerPort,
                   g_cfgFromFlash ? "flash" : "default");
    return 0;
}

int HalNet_DiscoverBroker(char *out_ip, int ip_len,
                          uint16_t *out_port, uint32_t timeout_ms)
{
    int fd;
    int bcast = 1;
    struct sockaddr_in dst;
    int attempt;
    uint32_t per_wait_ms;

    if (!g_wifiConnected || out_ip == NULL || ip_len < 16) {
        return -1;
    }

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return -1;
    }
    (void)setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &bcast, sizeof(bcast));

    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons((uint16_t)APP_DISCOVER_UDP_PORT);
    dst.sin_addr.s_addr = INADDR_BROADCAST;

    per_wait_ms = (timeout_ms >= 300U) ? (timeout_ms / 3U) : 200U;
    for (attempt = 0; attempt < 3; attempt++) {
        fd_set rfds;
        struct timeval tv;

        (void)sendto(fd, DISCOVER_PROBE_MSG, strlen(DISCOVER_PROBE_MSG), 0,
                     (struct sockaddr *)&dst, sizeof(dst));

        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);
        tv.tv_sec = (long)(per_wait_ms / 1000U);
        tv.tv_usec = (long)((per_wait_ms % 1000U) * 1000U);

        if (select(fd + 1, &rfds, NULL, NULL, &tv) > 0) {
            char rbuf[64];
            struct sockaddr_in from;
            socklen_t flen = sizeof(from);
            int n = recvfrom(fd, rbuf, sizeof(rbuf) - 1U, 0,
                             (struct sockaddr *)&from, &flen);
            if (n > 0) {
                rbuf[n] = '\0';
                if (strncmp(rbuf, DISCOVER_REPLY_PREFIX,
                            strlen(DISCOVER_REPLY_PREFIX)) == 0) {
                    int p = atoi(rbuf + strlen(DISCOVER_REPLY_PREFIX));
                    if (inet_ntop(AF_INET, &from.sin_addr, out_ip, (socklen_t)ip_len) != NULL) {
                        if (out_port != NULL && p > 0 && p <= 65535) {
                            *out_port = (uint16_t)p;
                        }
                        close(fd);
                        printf("[project] broker discovered via UDP: %s:%u\r\n",
                               out_ip, (unsigned int)(out_port ? *out_port : g_brokerPort));
                        return 0;
                    }
                }
            }
        }
    }

    close(fd);
    return -1;
}

int HalNet_ConnectWifi(void)
{
    int i;
    g_wifiConnected = 0;
    /* 允许通过 AT+WIFI=off 跳过 Wi-Fi，纯 USB 串口模式零等待启动。 */
    if (g_wifiSsid[0] == '\0' || strcmp(g_wifiSsid, "off") == 0) {
        printf("[project] wifi disabled (ssid=off), serial-only mode\r\n");
        return -1;
    }
    for (i = 1; i <= WIFI_CONNECT_RETRY; i++) {
        if (WiFi_connectHotspots(g_wifiSsid, g_wifiPsk) == WIFI_SUCCESS) {
            (void)snprintf(g_wifiIp, sizeof(g_wifiIp), "%s", WiFi_GetLocalIP());
            g_wifiConnected = 1;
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
    char discovered_ip[32];
    uint16_t discovered_port;

    if (cfg == NULL) {
        return -1;
    }
    g_netCfg = *cfg;
    g_cmdHandler = on_cmd;
    g_mqttConnected = 0;
    g_lastReconnectMs = HalTime_NowMs();

    if (cfg->broker_ip != NULL && cfg->broker_ip[0] != '\0') {
        (void)snprintf(g_brokerIp, sizeof(g_brokerIp), "%s", cfg->broker_ip);
    }
    if (cfg->broker_port > 0U) {
        g_brokerPort = cfg->broker_port;
    }
    if (!g_wifiConnected) {
        return -1;
    }

    /* 配置为 auto 时直接走 UDP 发现；固定 IP 直连失败时也自动探测一次新主机 IP。 */
    if (IsAutoBroker(g_brokerIp)) {
        discovered_port = g_brokerPort;
        if (HalNet_DiscoverBroker(discovered_ip, (int)sizeof(discovered_ip),
                                  &discovered_port, 1500U) == 0) {
            (void)snprintf(g_brokerIp, sizeof(g_brokerIp), "%s", discovered_ip);
            g_brokerPort = discovered_port;
            return Hi3861_MqttConnect();
        }
        return -1;
    }

    if (Hi3861_MqttConnect() == 0) {
        return 0;
    }

    discovered_port = g_brokerPort;
    if (HalNet_DiscoverBroker(discovered_ip, (int)sizeof(discovered_ip),
                              &discovered_port, 1200U) == 0) {
        (void)snprintf(g_brokerIp, sizeof(g_brokerIp), "%s", discovered_ip);
        g_brokerPort = discovered_port;
        return Hi3861_MqttConnect();
    }
    return -1;
}

int HalNet_MqttPublish(const char *topic, const char *payload)
{
    int len;
    uint32_t now_ms;

    if (!g_wifiConnected) {
        return -1;
    }
    len = (int)strlen(payload);
    if (g_mqttConnected && MQTTClient_pub((char *)topic, (unsigned char *)payload, len) == 0) {
        return 0;
    }

    /* 断线后按 10s 节流重连，避免单轮多点位上报反复阻塞主循环与串口遥测。 */
    if (g_mqttConnected) {
        g_mqttConnected = 0;
        (void)MQTTClient_unConnectServer();
    }
    now_ms = HalTime_NowMs();
    if ((now_ms - g_lastReconnectMs) < MQTT_RECONNECT_GAP_MS) {
        return -1;
    }
    g_lastReconnectMs = now_ms;

    if (Hi3861_MqttConnect() != 0) {
        char discovered_ip[32];
        uint16_t discovered_port = g_brokerPort;
        if (HalNet_DiscoverBroker(discovered_ip, (int)sizeof(discovered_ip),
                                  &discovered_port, 900U) == 0) {
            (void)snprintf(g_brokerIp, sizeof(g_brokerIp), "%s", discovered_ip);
            g_brokerPort = discovered_port;
            if (Hi3861_MqttConnect() != 0) {
                return -1;
            }
        } else {
            return -1;
        }
    }
    return MQTTClient_pub((char *)topic, (unsigned char *)payload, len);
}

void HalNet_MqttPoll(uint32_t timeout_ms)
{
    int i;

    /* LiteOS-M lwIP 首个分配的 TCP socket fd 通常为 0，故仅判断 < 0 与连接标志。 */
    if (!g_wifiConnected || !g_mqttConnected || g_tcp_socket_fd < 0) {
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
