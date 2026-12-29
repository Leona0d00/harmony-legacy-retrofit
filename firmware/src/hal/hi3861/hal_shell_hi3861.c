/*
 * Copyright (c) 2026 HDU IoT Application Project
 * Licensed under the Apache License, Version 2.0 (the "License");
 */

#include "hal_shell.h"
#include "app_config.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include "hi_at.h"
#include "hi_errno.h"
#include "hi_reset.h"

/* 保存上层注册的业务回调，供 AT 命令处理函数调用。 */
static HalShellCallbacks g_cbs;
static int g_shellReady = 0;

/* 去除 AT 参数两端的双引号（若有），兼容带引号与不带引号两种输入。 */
static void StripQuotes(const char *src, char *dst, size_t dst_len)
{
    size_t len;
    if (src == NULL || dst == NULL || dst_len == 0) {
        return;
    }
    if (src[0] == '"') {
        src++;
    }
    len = strlen(src);
    if (len > 0 && src[len - 1] == '"') {
        len--;
    }
    if (len >= dst_len) {
        len = dst_len - 1;
    }
    memcpy(dst, src, len);
    dst[len] = '\0';
}

/* 处理 AT+SHHELP：分段打印本项目内置串口命令，避免单次 hi_at_printf 超过 256B 缓冲区。 */
static hi_u32 CmdHelp(hi_s32 argc, const hi_char **argv)
{
    (void)argc;
    (void)argv;
    hi_at_printf("\r\n=== Harmony Legacy Retrofit AT Shell ===\r\n");
    hi_at_printf("  AT+SHHELP                      : show commands\r\n");
    hi_at_printf("  AT+STATUS                      : show node/source/mode/state\r\n");
    hi_at_printf("  AT+READ                        : read 5-sensor array\r\n");
    hi_at_printf("  AT+SRC=<auto|rs485|thermistor> : switch sensor data source\r\n");
    hi_at_printf("  AT+MODE=<readonly|auto|prop|manual|reset> : set mode\r\n");
    hi_at_printf("  AT+PWR=<0..100>                : manual set fan power %%\r\n");
    hi_at_printf("  AT+TELEM=<0|1>                 : toggle UART0 @TELEM stream\r\n");
    hi_at_printf("  AT+NET                         : show Wi-Fi & MQTT config\r\n");
    hi_at_printf("  AT+WIFI=<ssid>[,<psk>]         : save Wi-Fi to flash\r\n");
    hi_at_printf("  AT+MQTT=<ip|auto>[,<port>]     : save MQTT broker to flash\r\n");
    hi_at_printf("  AT+NETRST                      : reset flash net config\r\n");
    hi_at_printf("  AT+CAL=<adcL,tL_x10,adcH,tH_x10> : set thermistor 2-pt cal\r\n");
    hi_at_printf("  AT+REBOOT                      : software reboot board\r\nOK\r\n");
    return HI_ERR_SUCCESS;
}

/* 处理 AT+STATUS / AT+STATUS?：输出节点当前状态摘要。 */
static hi_u32 CmdStatus(hi_s32 argc, const hi_char **argv)
{
    char buf[256];
    (void)argc;
    (void)argv;
    if (!g_shellReady || g_cbs.get_status == NULL ||
        g_cbs.get_status(buf, (int)sizeof(buf)) != 0) {
        hi_at_printf("ERROR\r\n");
        return HI_ERR_FAILURE;
    }
    hi_at_printf("+STATUS:%s\r\nOK\r\n", buf);
    return HI_ERR_SUCCESS;
}

/* 处理 AT+READ / AT+READ?：即时采样一次本地 5 路传感器并回显。 */
static hi_u32 CmdRead(hi_s32 argc, const hi_char **argv)
{
    char buf[160];
    (void)argc;
    (void)argv;
    if (!g_shellReady || g_cbs.read_sensor == NULL ||
        g_cbs.read_sensor(buf, (int)sizeof(buf)) != 0) {
        hi_at_printf("ERROR\r\n");
        return HI_ERR_FAILURE;
    }
    hi_at_printf("+READ:%s\r\nOK\r\n", buf);
    return HI_ERR_SUCCESS;
}

/* 处理 AT+SRC=<auto|rs485|thermistor>：在线切换采集数据源。 */
static hi_u32 CmdSrc(hi_s32 argc, const hi_char **argv)
{
    char arg[32];
    if (!g_shellReady || g_cbs.set_source == NULL || argc < 1 || argv == NULL || argv[0] == NULL) {
        hi_at_printf("ERROR\r\n");
        return HI_ERR_FAILURE;
    }
    StripQuotes(argv[0], arg, sizeof(arg));
    if (g_cbs.set_source(arg) != 0) {
        hi_at_printf("ERROR: expected auto|rs485|thermistor\r\n");
        return HI_ERR_FAILURE;
    }
    hi_at_printf("+SRC:%s\r\nOK\r\n", arg);
    return HI_ERR_SUCCESS;
}

/* 处理 AT+MODE=<readonly|auto|prop|manual|reset>：切换控制模式或解除锁定。 */
static hi_u32 CmdMode(hi_s32 argc, const hi_char **argv)
{
    char arg[32];
    if (!g_shellReady || argc < 1 || argv == NULL || argv[0] == NULL) {
        hi_at_printf("ERROR\r\n");
        return HI_ERR_FAILURE;
    }
    StripQuotes(argv[0], arg, sizeof(arg));
    if (strcmp(arg, "reset") == 0) {
        if (g_cbs.reset_lockout == NULL || g_cbs.reset_lockout() != 0) {
            hi_at_printf("ERROR\r\n");
            return HI_ERR_FAILURE;
        }
        hi_at_printf("+MODE:reset_lockout\r\nOK\r\n");
        return HI_ERR_SUCCESS;
    }
    if (g_cbs.set_mode == NULL || g_cbs.set_mode(arg) != 0) {
        hi_at_printf("ERROR: expected readonly|auto|prop|manual|reset\r\n");
        return HI_ERR_FAILURE;
    }
    hi_at_printf("+MODE:%s\r\nOK\r\n", arg);
    return HI_ERR_SUCCESS;
}

/* 处理 AT+PWR=<0..100>：切入手动模式并设置执行器功率。 */
static hi_u32 CmdPower(hi_s32 argc, const hi_char **argv)
{
    int pct;
    if (!g_shellReady || g_cbs.set_power == NULL || argc < 1 || argv == NULL || argv[0] == NULL) {
        hi_at_printf("ERROR: usage AT+PWR=<0..100>\r\n");
        return HI_ERR_FAILURE;
    }
    pct = atoi(argv[0]);
    if (pct < 0 || pct > 100 || g_cbs.set_power(pct) != 0) {
        hi_at_printf("ERROR: power out of range 0..100\r\n");
        return HI_ERR_FAILURE;
    }
    hi_at_printf("+PWR:%d\r\nOK\r\n", pct);
    return HI_ERR_SUCCESS;
}

/* 处理 AT+TELEM=<0|1>：开关 UART0 @TELEM 遥测镜像流。 */
static hi_u32 CmdTelem(hi_s32 argc, const hi_char **argv)
{
    int en;
    if (!g_shellReady || g_cbs.set_telem == NULL || argc < 1 || argv == NULL || argv[0] == NULL) {
        hi_at_printf("ERROR: usage AT+TELEM=<0|1>\r\n");
        return HI_ERR_FAILURE;
    }
    en = atoi(argv[0]) ? 1 : 0;
    if (g_cbs.set_telem(en) != 0) {
        hi_at_printf("ERROR\r\n");
        return HI_ERR_FAILURE;
    }
    hi_at_printf("+TELEM:%d\r\nOK\r\n", en);
    return HI_ERR_SUCCESS;
}

/* 处理 AT+NET / AT+NET?：输出当前联网配置摘要（密码脱敏）。 */
static hi_u32 CmdNet(hi_s32 argc, const hi_char **argv)
{
    char buf[192];
    (void)argc;
    (void)argv;
    if (!g_shellReady || g_cbs.get_net_cfg == NULL ||
        g_cbs.get_net_cfg(buf, (int)sizeof(buf)) != 0) {
        hi_at_printf("ERROR\r\n");
        return HI_ERR_FAILURE;
    }
    hi_at_printf("+NET:%s\r\nOK\r\n", buf);
    return HI_ERR_SUCCESS;
}

/* 处理 AT+WIFI=<ssid>[,<psk>]：持久化写入 Wi-Fi 配置到板载 Flash。 */
static hi_u32 CmdWifi(hi_s32 argc, const hi_char **argv)
{
    char ssid[64];
    char psk[64];
    if (!g_shellReady || g_cbs.set_wifi_cfg == NULL ||
        argc < 1 || argv == NULL || argv[0] == NULL) {
        hi_at_printf("ERROR: usage AT+WIFI=<ssid>[,<psk>]\r\n");
        return HI_ERR_FAILURE;
    }
    StripQuotes(argv[0], ssid, sizeof(ssid));
    psk[0] = '\0';
    if (argc >= 2 && argv[1] != NULL) {
        StripQuotes(argv[1], psk, sizeof(psk));
    }
    if (g_cbs.set_wifi_cfg(ssid, psk) != 0) {
        hi_at_printf("ERROR: save wifi failed\r\n");
        return HI_ERR_FAILURE;
    }
    hi_at_printf("+WIFI:saved (run AT+REBOOT to apply)\r\nOK\r\n");
    return HI_ERR_SUCCESS;
}

/* 处理 AT+MQTT=<ip|auto>[,<port>]：持久化写入 MQTT Broker 配置到板载 Flash。 */
static hi_u32 CmdMqtt(hi_s32 argc, const hi_char **argv)
{
    char ip[64];
    int port = APP_MQTT_BROKER_PORT;
    if (!g_shellReady || g_cbs.set_mqtt_cfg == NULL ||
        argc < 1 || argv == NULL || argv[0] == NULL) {
        hi_at_printf("ERROR: usage AT+MQTT=<ip|auto>[,<port>]\r\n");
        return HI_ERR_FAILURE;
    }
    StripQuotes(argv[0], ip, sizeof(ip));
    if (argc >= 2 && argv[1] != NULL) {
        port = atoi(argv[1]);
        if (port <= 0 || port > 65535) {
            hi_at_printf("ERROR: invalid port\r\n");
            return HI_ERR_FAILURE;
        }
    }
    if (g_cbs.set_mqtt_cfg(ip, (uint16_t)port) != 0) {
        hi_at_printf("ERROR: save mqtt failed\r\n");
        return HI_ERR_FAILURE;
    }
    hi_at_printf("+MQTT:saved (run AT+REBOOT to apply)\r\nOK\r\n");
    return HI_ERR_SUCCESS;
}

/* 处理 AT+NETRST：清除 Flash 联网配置覆盖，恢复为编译期默认值。 */
static hi_u32 CmdNetReset(hi_s32 argc, const hi_char **argv)
{
    (void)argc;
    (void)argv;
    if (!g_shellReady || g_cbs.reset_net_cfg == NULL || g_cbs.reset_net_cfg() != 0) {
        hi_at_printf("ERROR\r\n");
        return HI_ERR_FAILURE;
    }
    hi_at_printf("+NETRST:default (run AT+REBOOT to apply)\r\nOK\r\n");
    return HI_ERR_SUCCESS;
}

/* 处理 AT+CAL=<adc_low>,<temp_low_x10>,<adc_high>,<temp_high_x10>：在线校准热敏两点参数。 */
static hi_u32 CmdCal(hi_s32 argc, const hi_char **argv)
{
    int adc_l, t_l, adc_h, t_h;
    if (!g_shellReady || g_cbs.set_therm_cal == NULL || argc != 4 || argv == NULL) {
        hi_at_printf("ERROR: usage AT+CAL=<adcL>,<tL_x10>,<adcH>,<tH_x10>\r\n");
        return HI_ERR_FAILURE;
    }
    adc_l = atoi(argv[0]);
    t_l   = atoi(argv[1]);
    adc_h = atoi(argv[2]);
    t_h   = atoi(argv[3]);
    if (adc_l <= 0 || adc_h <= 0 || t_l < 0 || t_h < 0 ||
        g_cbs.set_therm_cal((uint16_t)adc_l, (uint16_t)t_l,
                            (uint16_t)adc_h, (uint16_t)t_h) != 0) {
        hi_at_printf("ERROR\r\n");
        return HI_ERR_FAILURE;
    }
    hi_at_printf("+CAL:%d,%d,%d,%d\r\nOK\r\n", adc_l, t_l, adc_h, t_h);
    return HI_ERR_SUCCESS;
}

/* 处理 AT+REBOOT：执行开发板软复位。 */
static hi_u32 CmdReboot(hi_s32 argc, const hi_char **argv)
{
    (void)argc;
    (void)argv;
    hi_at_printf("+REBOOT:now\r\nOK\r\n");
    hi_hard_reboot(HI_SYS_REBOOT_CAUSE_CMD);
    return HI_ERR_SUCCESS;
}

/* SDK 要求注册给 hi_at_register_cmd 的命令表必须为常量数组，且回调函数指针唯一。 */
static const at_cmd_func g_retrofitAtTbl[] = {
    {"+SHHELP", 7, HI_NULL, CmdHelp,     HI_NULL, CmdHelp},
    {"+STATUS", 7, HI_NULL, CmdStatus,   HI_NULL, CmdStatus},
    {"+READ",   5, HI_NULL, CmdRead,     HI_NULL, CmdRead},
    {"+SRC",    4, HI_NULL, HI_NULL,     CmdSrc,  HI_NULL},
    {"+MODE",   5, HI_NULL, HI_NULL,     CmdMode, HI_NULL},
    {"+PWR",    4, HI_NULL, HI_NULL,     CmdPower, HI_NULL},
    {"+TELEM",  6, HI_NULL, HI_NULL,     CmdTelem, HI_NULL},
    {"+NET",    4, HI_NULL, CmdNet,      HI_NULL, CmdNet},
    {"+WIFI",   5, HI_NULL, HI_NULL,     CmdWifi, HI_NULL},
    {"+MQTT",   5, HI_NULL, HI_NULL,     CmdMqtt, HI_NULL},
    {"+NETRST", 7, HI_NULL, HI_NULL,     HI_NULL, CmdNetReset},
    {"+CAL",    4, HI_NULL, HI_NULL,     CmdCal,  HI_NULL},
    {"+REBOOT", 7, HI_NULL, HI_NULL,     HI_NULL, CmdReboot},
};

int HalShell_Init(const HalShellCallbacks *cbs)
{
#if APP_AT_SHELL_ENABLE
    if (cbs == NULL) {
        return -1;
    }
    g_cbs = *cbs;
    g_shellReady = 1;
    if (hi_at_register_cmd(g_retrofitAtTbl,
                           (hi_u16)(sizeof(g_retrofitAtTbl) / sizeof(g_retrofitAtTbl[0]))) != HI_ERR_SUCCESS) {
        return -1;
    }
    return 0;
#else
    (void)cbs;
    return 0;
#endif
}
