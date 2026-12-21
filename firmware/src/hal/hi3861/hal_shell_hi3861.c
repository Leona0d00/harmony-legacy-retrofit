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

/* 去除 AT 参数两端的双引号（若有），兼容 AT+SRC=thermistor 与 AT+SRC="thermistor"。 */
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

/* 处理 AT+HELP：打印本项目内置的轻量串口命令列表。 */
static hi_u32 CmdHelp(hi_s32 argc, const hi_char **argv)
{
    (void)argc;
    (void)argv;
    hi_at_printf("\r\n=== Harmony Legacy Retrofit AT Shell ===\r\n");
    hi_at_printf("  AT+SHHELP                      : show commands\r\n");
    hi_at_printf("  AT+STATUS                      : show node/source/mode/state\r\n");
    hi_at_printf("  AT+READ                        : read thermistor ADC5 & IO7\r\n");
    hi_at_printf("  AT+SRC=<auto|rs485|thermistor> : switch sensor data source\r\n");
    hi_at_printf("  AT+MODE=<readonly|auto|prop|manual|reset> : set mode\r\n");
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

/* 处理 AT+READ / AT+READ?：即时采集一次本地热敏传感器并回显。 */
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

/* SDK 要求注册给 hi_at_register_cmd 的命令表必须为常量数组。 */
static const at_cmd_func g_retrofitAtTbl[] = {
    {"+SHHELP", 7, HI_NULL, CmdHelp,   HI_NULL, CmdHelp},
    {"+STATUS", 7, HI_NULL, CmdStatus, HI_NULL, CmdStatus},
    {"+READ",   5, HI_NULL, CmdRead,   HI_NULL, CmdRead},
    {"+SRC",    4, HI_NULL, HI_NULL,   CmdSrc,  HI_NULL},
    {"+MODE",   5, HI_NULL, HI_NULL,   CmdMode, HI_NULL},
    {"+CAL",    4, HI_NULL, HI_NULL,   CmdCal,  HI_NULL},
    {"+REBOOT", 7, HI_NULL, HI_NULL,   HI_NULL, CmdReboot},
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
