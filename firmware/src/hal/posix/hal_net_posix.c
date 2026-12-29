/*
 * Copyright (c) 2026 HDU IoT Application Project
 * Licensed under the Apache License, Version 2.0 (the "License");
 */

/* 零外部库依赖的轻量 POSIX TCP MQTT 3.1.1 客户端（支持 CONNECT/PUBLISH/SUBSCRIBE/PINGREQ）。 */

#define _POSIX_C_SOURCE 200809L
#include "hal_net.h"
#include "hal_time.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <stdio.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#define MQTT_KEEPALIVE_S 60
#define MQTT_BUF_MAX     1024

/* 当前 TCP 套接字与配置缓存；g_sock == -1 表示未连接。 */
static int g_sock = -1;
static HalNetConfig g_cfg;
static HalNet_CmdHandler g_onCmd = NULL;
static uint32_t g_lastPingMs = 0;
static uint16_t g_packetId = 1;

/* 发送完整缓冲区字节；返回 0 成功，-1 失败。 */
static int SendAll(int fd, const uint8_t *buf, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, buf + sent, len - sent, MSG_NOSIGNAL);
        if (n <= 0) {
            return -1;
        }
        sent += (size_t)n;
    }
    return 0;
}

/* 按 MQTT 3.1.1 规范编码剩余长度字段，返回占用字节数。 */
static size_t EncodeRemLen(uint8_t *out, size_t len)
{
    size_t idx = 0;
    do {
        uint8_t b = (uint8_t)(len % 128U);
        len /= 128U;
        if (len > 0) {
            b |= 0x80U;
        }
        out[idx++] = b;
    } while (len > 0 && idx < 4);
    return idx;
}

/* 写入 2 字节大端长度前缀的 UTF-8 字符串，返回新偏移。 */
static size_t PutMqttStr(uint8_t *buf, size_t pos, const char *s)
{
    uint16_t slen = (uint16_t)strlen(s);
    buf[pos++] = (uint8_t)((slen >> 8) & 0xFFU);
    buf[pos++] = (uint8_t)(slen & 0xFFU);
    memcpy(buf + pos, s, slen);
    return pos + slen;
}

/* 在超时内读取精确 len 字节；返回 0 成功，-1 超时或断开。 */
static int RecvExact(int fd, uint8_t *buf, size_t len, uint32_t timeout_ms)
{
    size_t got = 0;
    while (got < len) {
        fd_set rfds;
        struct timeval tv;
        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);
        tv.tv_sec = (time_t)(timeout_ms / 1000U);
        tv.tv_usec = (suseconds_t)((timeout_ms % 1000U) * 1000U);
        if (select(fd + 1, &rfds, NULL, NULL, &tv) <= 0) {
            return -1;
        }
        ssize_t n = recv(fd, buf + got, len - got, 0);
        if (n <= 0) {
            return -1;
        }
        got += (size_t)n;
    }
    return 0;
}

/* 订阅单个 QoS 0 主题；返回 0 成功。 */
static int MqttSubscribe(const char *topic)
{
    uint8_t pkt[MQTT_BUF_MAX];
    uint8_t body[MQTT_BUF_MAX];
    size_t bpos = 0;
    size_t pos = 0;
    uint16_t pid = g_packetId++;

    body[bpos++] = (uint8_t)((pid >> 8) & 0xFFU);
    body[bpos++] = (uint8_t)(pid & 0xFFU);
    bpos = PutMqttStr(body, bpos, topic);
    body[bpos++] = 0x00;

    pkt[pos++] = 0x82;
    pos += EncodeRemLen(pkt + pos, bpos);
    memcpy(pkt + pos, body, bpos);
    pos += bpos;

    return SendAll(g_sock, pkt, pos);
}

/* 建立 TCP 连接并完成 MQTT CONNECT 握手与下行订阅；返回 0 成功。 */
static int MqttConnect(void)
{
    struct sockaddr_in addr;
    uint8_t pkt[MQTT_BUF_MAX];
    uint8_t body[MQTT_BUF_MAX];
    uint8_t connack[4];
    size_t bpos = 0;
    size_t pos = 0;
    uint8_t flags = 0x02; /* Clean Session */
    int has_user = (g_cfg.username != NULL && g_cfg.username[0] != '\0');
    int has_pass = (g_cfg.password != NULL && g_cfg.password[0] != '\0');

    if (g_sock >= 0) {
        close(g_sock);
        g_sock = -1;
    }

    g_sock = socket(AF_INET, SOCK_STREAM, 0);
    if (g_sock < 0) {
        return -1;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(g_cfg.broker_port);
    if (inet_pton(AF_INET, g_cfg.broker_ip, &addr.sin_addr) <= 0) {
        struct hostent *he = gethostbyname(g_cfg.broker_ip);
        if (he == NULL) {
            close(g_sock);
            g_sock = -1;
            return -1;
        }
        memcpy(&addr.sin_addr, he->h_addr_list[0], sizeof(addr.sin_addr));
    }

    if (connect(g_sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(g_sock);
        g_sock = -1;
        return -1;
    }

    if (has_user) {
        flags |= 0x80;
    }
    if (has_pass) {
        flags |= 0x40;
    }

    bpos = PutMqttStr(body, bpos, "MQTT");
    body[bpos++] = 0x04; /* MQTT 3.1.1 */
    body[bpos++] = flags;
    body[bpos++] = (uint8_t)((MQTT_KEEPALIVE_S >> 8) & 0xFFU);
    body[bpos++] = (uint8_t)(MQTT_KEEPALIVE_S & 0xFFU);
    bpos = PutMqttStr(body, bpos, g_cfg.client_id);
    if (has_user) {
        bpos = PutMqttStr(body, bpos, g_cfg.username);
    }
    if (has_pass) {
        bpos = PutMqttStr(body, bpos, g_cfg.password);
    }

    pkt[pos++] = 0x10;
    pos += EncodeRemLen(pkt + pos, bpos);
    memcpy(pkt + pos, body, bpos);
    pos += bpos;

    if (SendAll(g_sock, pkt, pos) != 0 ||
        RecvExact(g_sock, connack, 4, 3000) != 0 ||
        connack[0] != 0x20 || connack[3] != 0x00) {
        close(g_sock);
        g_sock = -1;
        return -1;
    }

    g_lastPingMs = HalTime_NowMs();
    if (g_cfg.cmd_topic != NULL && g_cfg.cmd_topic[0] != '\0') {
        (void)MqttSubscribe(g_cfg.cmd_topic);
    }
    return 0;
}

int HalNet_LoadNetConfig(char *broker_ip, int ip_len, uint16_t *broker_port)
{
    (void)broker_ip;
    (void)ip_len;
    (void)broker_port;
    return 0;
}

int HalNet_SaveWifiConfig(const char *ssid, const char *psk)
{
    (void)ssid;
    (void)psk;
    return -1;
}

int HalNet_SaveMqttConfig(const char *broker_ip, uint16_t broker_port)
{
    (void)broker_ip;
    (void)broker_port;
    return -1;
}

int HalNet_ResetNetConfig(void)
{
    return -1;
}

int HalNet_FormatNetConfig(char *buf, int buf_len)
{
    if (buf == NULL || buf_len <= 0) {
        return -1;
    }
    (void)snprintf(buf, (size_t)buf_len,
                   "ssid=posix,psk=***,broker=%s:%u,src=cli",
                   (g_cfg.broker_ip != NULL) ? g_cfg.broker_ip : "127.0.0.1",
                   (unsigned int)g_cfg.broker_port);
    return 0;
}

int HalNet_DiscoverBroker(char *out_ip, int ip_len,
                          uint16_t *out_port, uint32_t timeout_ms)
{
    (void)out_ip;
    (void)ip_len;
    (void)out_port;
    (void)timeout_ms;
    return -1;
}

int HalNet_ConnectWifi(void)
{
    printf("[project] posix network ready (host=linux)\n");
    return 0;
}

const char *HalNet_GetIp(void)
{
    return "127.0.0.1";
}

int HalNet_MqttInit(const HalNetConfig *cfg, HalNet_CmdHandler on_cmd)
{
    if (cfg == NULL) {
        return -1;
    }
    g_cfg = *cfg;
    g_onCmd = on_cmd;
    return MqttConnect();
}

int HalNet_MqttPublish(const char *topic, const char *payload)
{
    uint8_t pkt[MQTT_BUF_MAX];
    uint8_t body[MQTT_BUF_MAX];
    size_t bpos = 0;
    size_t pos = 0;
    size_t plen = strlen(payload);

    if (strlen(topic) + plen + 16U > sizeof(body)) {
        return -1;
    }
    bpos = PutMqttStr(body, bpos, topic);
    memcpy(body + bpos, payload, plen);
    bpos += plen;

    pkt[pos++] = 0x30; /* PUBLISH QoS 0 */
    pos += EncodeRemLen(pkt + pos, bpos);
    memcpy(pkt + pos, body, bpos);
    pos += bpos;

    if (g_sock >= 0 && SendAll(g_sock, pkt, pos) == 0) {
        return 0;
    }
    if (MqttConnect() != 0) {
        return -1;
    }
    return SendAll(g_sock, pkt, pos);
}

void HalNet_MqttPoll(uint32_t timeout_ms)
{
    fd_set rfds;
    struct timeval tv;
    uint32_t now = HalTime_NowMs();

    if (g_sock < 0) {
        return;
    }
    if (now - g_lastPingMs >= 20000U) {
        static const uint8_t pingreq[2] = {0xC0, 0x00};
        if (SendAll(g_sock, pingreq, 2) == 0) {
            g_lastPingMs = now;
        }
    }

    FD_ZERO(&rfds);
    FD_SET(g_sock, &rfds);
    tv.tv_sec = (time_t)(timeout_ms / 1000U);
    tv.tv_usec = (suseconds_t)((timeout_ms % 1000U) * 1000U);

    while (select(g_sock + 1, &rfds, NULL, NULL, &tv) > 0) {
        uint8_t hdr = 0;
        uint8_t b = 0;
        size_t rem_len = 0;
        size_t mult = 1;
        uint8_t body[MQTT_BUF_MAX];

        if (RecvExact(g_sock, &hdr, 1, 200) != 0) {
            close(g_sock);
            g_sock = -1;
            return;
        }
        do {
            if (RecvExact(g_sock, &b, 1, 200) != 0) {
                close(g_sock);
                g_sock = -1;
                return;
            }
            rem_len += (size_t)(b & 0x7FU) * mult;
            mult *= 128U;
        } while ((b & 0x80U) != 0 && mult <= 128U * 128U * 128U);

        if (rem_len >= sizeof(body)) {
            close(g_sock);
            g_sock = -1;
            return;
        }
        if (rem_len > 0 && RecvExact(g_sock, body, rem_len, 500) != 0) {
            close(g_sock);
            g_sock = -1;
            return;
        }

        if ((hdr & 0xF0U) == 0x30U && rem_len >= 2) {
            uint16_t tlen = (uint16_t)(((uint16_t)body[0] << 8) | body[1]);
            uint8_t qos = (uint8_t)((hdr >> 1) & 0x03U);
            size_t p_off = 2U + tlen + ((qos > 0) ? 2U : 0U);
            if (p_off <= rem_len && g_onCmd != NULL) {
                char topic[128];
                char payload[512];
                size_t tc = (tlen < sizeof(topic) - 1U) ? tlen : (sizeof(topic) - 1U);
                size_t pc = ((rem_len - p_off) < sizeof(payload) - 1U)
                                ? (rem_len - p_off)
                                : (sizeof(payload) - 1U);
                memcpy(topic, body + 2, tc);
                topic[tc] = '\0';
                memcpy(payload, body + p_off, pc);
                payload[pc] = '\0';
                g_onCmd(topic, payload);
            }
        }

        /* 立即检查是否还有粘包的下一帧。 */
        FD_ZERO(&rfds);
        FD_SET(g_sock, &rfds);
        tv.tv_sec = 0;
        tv.tv_usec = 0;
    }
}
