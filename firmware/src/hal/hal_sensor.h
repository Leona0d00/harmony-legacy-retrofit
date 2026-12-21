/*
 * Copyright (c) 2026 HDU IoT Application Project
 * Licensed under the Apache License, Version 2.0 (the "License");
 */

#ifndef HAL_SENSOR_H
#define HAL_SENSOR_H

#include <stdint.h>

/* 本地热敏传感器单次采样结果。 */
typedef struct {
    uint8_t  present;     /* 1 表示检测到有效分压信号（模块在位），0 表示未接入或异常。 */
    uint16_t adc_raw;     /* ADC 原始采样码值（均值滤波后）。 */
    uint16_t voltage_mv;  /* 按 3.3V 满轨标定换算的模拟电压（mV）。 */
    uint16_t temp_x10;    /* 校准换算后的温度值（0.1℃ 单位，例如 250 表示 25.0℃）。 */
    uint8_t  do_state;    /* 比较器数字输出 DO 电平（0 或 1）。 */
} HalSensorSample;

/* 初始化本地板载传感器接口（Hi3861 配置 ADC5/GPIO7；POSIX 为空实现）。返回 0 成功。 */
int HalSensor_Init(void);

/* 采样热敏传感器并填充 `out`（不可为空）。模块在位返回 0，未接入或参数无效返回 -1。 */
int HalSensor_ReadThermistor(HalSensorSample *out);

/* 在线更新热敏两点校准参数（0.1℃ 单位）；参数非法（两点 ADC 相等）返回 -1，成功返回 0。 */
int HalSensor_SetThermCal(uint16_t adc_low, uint16_t temp_low_x10,
                          uint16_t adc_high, uint16_t temp_high_x10);

#endif
