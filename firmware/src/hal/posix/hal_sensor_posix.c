/*
 * Copyright (c) 2026 HDU IoT Application Project
 * Licensed under the Apache License, Version 2.0 (the "License");
 */

#include "hal_sensor.h"

#include <stddef.h>
#include <string.h>

/* POSIX 后端虚拟风扇功率状态（仅用于保持跨平台接口一致）。 */
static uint8_t g_posixFanPct = 0;

int HalSensor_Init(void)
{
    g_posixFanPct = 0;
    return 0;
}

void HalSensor_SetFanPower(uint8_t pct)
{
    g_posixFanPct = (pct > 100U) ? 100U : pct;
}

uint8_t HalSensor_GetFanPower(void)
{
    return g_posixFanPct;
}

void HalSensor_PollLatch(uint8_t *touch_latched, uint8_t *sound_latched)
{
    (void)touch_latched;
    (void)sound_latched;
}

int HalSensor_SetThermCal(uint16_t adc_low, uint16_t temp_low_x10,
                          uint16_t adc_high, uint16_t temp_high_x10)
{
    (void)adc_low;
    (void)temp_low_x10;
    (void)adc_high;
    (void)temp_high_x10;
    return 0;
}

/* Linux POSIX 节点无物理热敏 ADC，始终返回未接入以保持自动模式走 RS485。 */
int HalSensor_ReadThermistor(HalSensorSample *out)
{
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }
    return -1;
}
