/*
 * Copyright (c) 2026 HDU IoT Application Project
 * Licensed under the Apache License, Version 2.0 (the "License");
 */

#ifndef HAL_SHELL_H
#define HAL_SHELL_H

#include <stdint.h>

/* 轻量串口 Shell 回调表，解耦 HAL 层与 app_core 内部状态。 */
typedef struct {
    int (*get_status)(char *buf, int buf_len);
    int (*read_sensor)(char *buf, int buf_len);
    int (*set_source)(const char *src_name);
    int (*set_mode)(const char *mode_name);
    int (*reset_lockout)(void);
    int (*set_therm_cal)(uint16_t adc_low, uint16_t temp_low_x10,
                         uint16_t adc_high, uint16_t temp_high_x10);
    int (*set_power)(int pct);
    int (*set_telem)(int enable);
    int (*get_net_cfg)(char *buf, int buf_len);
    int (*set_wifi_cfg)(const char *ssid, const char *psk);
    int (*set_mqtt_cfg)(const char *ip, uint16_t port);
    int (*reset_net_cfg)(void);
} HalShellCallbacks;

/* 初始化轻量命令行交互接口（Hi3861 注册 UART0 AT 命令表；POSIX 为空桩）。返回 0 成功。 */
int HalShell_Init(const HalShellCallbacks *cbs);

#endif
