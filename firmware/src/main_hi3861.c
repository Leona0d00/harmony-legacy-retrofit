/*
 * Copyright (c) 2026 HDU IoT Application Project
 * Licensed under the Apache License, Version 2.0 (the "License");
 */

#include <stdio.h>

#include "ohos_init.h"
#include "cmsis_os2.h"

#include "app_config.h"
#include "app_core.h"

static void ProjectTask(void)
{
    AppRuntimeCfg cfg;
    cfg.serial_port      = "UART1";
    cfg.baudrate         = APP_RS485_BAUDRATE;
    cfg.broker_ip        = APP_MQTT_BROKER_IP;
    cfg.broker_port      = APP_MQTT_BROKER_PORT;
    cfg.control_enable   = APP_CONTROL_ENABLE;
    cfg.poll_ms_override = 0;

    AppCore_Run(&cfg);
}

static void ProjectEntry(void)
{
    osThreadAttr_t attr = {0};

    printf("[project] hi3861 start\r\n");
    attr.name       = "ProjectTask";
    attr.stack_size = 1024 * 10;
    attr.priority   = osPriorityNormal;

    if (osThreadNew((osThreadFunc_t)ProjectTask, NULL, &attr) == NULL) {
        printf("[project] create task failed\r\n");
    }
}
SYS_RUN(ProjectEntry);
