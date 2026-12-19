/*
 * Copyright (c) 2026 HDU IoT Application Project
 * Licensed under the Apache License, Version 2.0 (the "License");
 */

/* Linux / WSL 原生运行入口：支持命令行覆盖串口、Broker 与闭环控制开关。 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_config.h"
#include "app_core.h"

static void PrintUsage(const char *prog)
{
    printf("用法: %s [选项]\n"
           "  --port <串口>        串口设备路径（默认: %s）\n"
           "  --baud <波特率>      波特率（默认: %d）\n"
           "  --broker <IP>        MQTT Broker 地址（默认: %s）\n"
           "  --mqtt-port <端口>   MQTT 端口（默认: %d）\n"
           "  --poll-ms <毫秒>     覆盖轮询周期（默认取设备 profile）\n"
           "  --control-enable     启动即进入自动闭环控制模式（auto）\n"
           "  -h, --help           显示帮助\n",
           prog, APP_POSIX_SERIAL_PORT, APP_RS485_BAUDRATE,
           APP_MQTT_BROKER_IP, APP_MQTT_BROKER_PORT);
}

int main(int argc, char **argv)
{
    AppRuntimeCfg cfg;
    int i;

    setvbuf(stdout, NULL, _IONBF, 0);

    cfg.serial_port      = APP_POSIX_SERIAL_PORT;
    cfg.baudrate         = APP_RS485_BAUDRATE;
    cfg.broker_ip        = "127.0.0.1";
    cfg.broker_port      = APP_MQTT_BROKER_PORT;
    cfg.control_enable   = APP_CONTROL_ENABLE;
    cfg.poll_ms_override = 0;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            cfg.serial_port = argv[++i];
        } else if (strcmp(argv[i], "--baud") == 0 && i + 1 < argc) {
            cfg.baudrate = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--broker") == 0 && i + 1 < argc) {
            cfg.broker_ip = argv[++i];
        } else if (strcmp(argv[i], "--mqtt-port") == 0 && i + 1 < argc) {
            cfg.broker_port = (uint16_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--poll-ms") == 0 && i + 1 < argc) {
            cfg.poll_ms_override = (uint16_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--control-enable") == 0) {
            cfg.control_enable = 1;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            PrintUsage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "未知参数: %s\n", argv[i]);
            PrintUsage(argv[0]);
            return 1;
        }
    }

    AppCore_Run(&cfg);
    return 0;
}
