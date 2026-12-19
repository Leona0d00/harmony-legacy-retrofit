/*
 * Copyright (c) 2026 HDU IoT Application Project
 * Licensed under the Apache License, Version 2.0 (the "License");
 */

#ifndef APP_CORE_H
#define APP_CORE_H

#include <stdint.h>

/* 跨平台运行期启动参数（Hi3861 从 app_config.h 填充，Linux 支持 CLI 覆盖）。 */
typedef struct {
    const char *serial_port;
    uint32_t baudrate;
    const char *broker_ip;
    uint16_t broker_port;
    int control_enable;
    uint16_t poll_ms_override;
} AppRuntimeCfg;

/* 启动主业务闭环循环（轮询 -> 告警 -> 控制 -> 审计上报 -> 下行命令 -> 心跳）。 */
void AppCore_Run(const AppRuntimeCfg *cfg);

#endif
