/*
 * Copyright (c) 2026 HDU IoT Application Project
 * Licensed under the Apache License, Version 2.0 (the "License");
 */

#include "profile_template.h"
#include <stddef.h>

static const DevicePoint g_templatePoints[] = {
    {"温度", 0x0000, 10, 800},
};

const DeviceProfile g_templateProfile = {
    .name         = "设备模板",
    .slave        = 1,
    .poll_ms      = 1000,
    .point_num    = sizeof(g_templatePoints) / sizeof(g_templatePoints[0]),
    .points       = g_templatePoints,
    .actuator_num = 0,
    .actuators    = NULL,
};
