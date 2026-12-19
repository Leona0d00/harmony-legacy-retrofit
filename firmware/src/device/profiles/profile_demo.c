/*
 * Copyright (c) 2026 HDU IoT Application Project
 * Licensed under the Apache License, Version 2.0 (the "License");
 */

#include "profile_demo.h"

static const DevicePoint g_demoPoints[] = {
    {"温度", 0x0000, 10, 800},
    {"湿度", 0x0001, 10,   0},
    {"状态", 0x0002,  1,   0},
};

static const ActuatorProfile g_demoActuators[] = {
    {
        .name               = "冷却风机",
        .slave              = 1,
        .kind               = ACTUATOR_COIL,
        .addr               = 0x0000,
        .feedback_addr      = 0x0000,
        .power_reg_addr     = 0x0003,
        .on_raw             = 1,
        .off_raw            = 0,
        .failsafe_raw       = 0,
        .hysteresis_off_raw = 600,   /* 60.0℃ 关断（与 80.0℃ 告警线形成 20.0℃ 回差窗口） */
        .setpoint_raw       = 700,   /* 70.0℃ 比例恒温设定点 */
        .prop_band_raw      = 150,   /* 15.0℃ 比例带：70℃ -> 0%，85℃ 及以上 -> 100% */
        .trigger_point_idx  = 0,
        .min_interval_ms    = 3000,
    },
};

const DeviceProfile g_demoProfile = {
    .name         = "普中演示从站 v1",
    .slave        = 1,
    .poll_ms      = 1000,
    .point_num    = sizeof(g_demoPoints) / sizeof(g_demoPoints[0]),
    .points       = g_demoPoints,
    .actuator_num = sizeof(g_demoActuators) / sizeof(g_demoActuators[0]),
    .actuators    = g_demoActuators,
};
