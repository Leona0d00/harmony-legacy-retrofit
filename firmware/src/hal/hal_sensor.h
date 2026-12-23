/*
 * Copyright (c) 2026 HDU IoT Application Project
 * Licensed under the Apache License, Version 2.0 (the "License");
 */

#ifndef HAL_SENSOR_H
#define HAL_SENSOR_H

#include <stdint.h>

/* 本地多传感器单次采样结果（热敏/光敏/触摸/声音/雨滴）。 */
typedef struct {
    uint8_t  present;     /* 1 表示热敏检测到有效分压信号（模块在位），0 表示未接入或异常。 */
    uint16_t adc_raw;     /* 热敏 ADC5 (IO11) 原始采样码值（均值滤波后）。 */
    uint16_t voltage_mv;  /* 热敏按 3.3V 满轨标定换算的模拟电压（mV）。 */
    uint16_t temp_x10;    /* 热敏校准换算后的温度值（0.1℃ 单位，例如 250 表示 25.0℃）。 */
    uint8_t  do_state;    /* 触摸模块 DO (IO7) 电平（0 或 1，兼容旧字段名）。 */
    uint16_t light_adc;   /* 光敏 ADC2 (IO5) 原始采样码值。 */
    uint8_t  light_do;    /* 光敏 DO (IO10) 比较器电平（0=强光，1=暗态）。 */
    uint8_t  touch_do;    /* 触摸传感器 DO (IO7) 电平（1=触摸，0=待机）。 */
    uint8_t  sound_do;    /* 声音传感器 DO (IO9) 电平（0=异响触发，1=安静）。 */
    uint8_t  rain_do;     /* 雨滴传感器 DO (IO13) 电平（0=浸水触发，1=干燥）。 */
} HalSensorSample;

/* 初始化本地板载多传感器与 IO14 PWM5 风扇执行器（POSIX 为空实现）。 */
int HalSensor_Init(void);

/* 采样全部本地传感器并填充 `out`（不可为空）；若风扇运行中则自动执行 15ms PWM 消隐。 */
int HalSensor_ReadThermistor(HalSensorSample *out);

/* 高频轮询锁存瞬态脉冲（触摸=1 / 声音=0），避免主循环间隔内漏采。 */
void HalSensor_PollLatch(uint8_t *touch_latched, uint8_t *sound_latched);

/* 设置本地 IO14 PWM5 直流风扇输出功率（0..100%）。 */
void HalSensor_SetFanPower(uint8_t pct);

/* 读取当前本地风扇目标功率（0..100%）。 */
uint8_t HalSensor_GetFanPower(void);

/* 在线更新热敏两点校准参数（0.1℃ 单位）；参数非法（两点 ADC 相等）返回 -1，成功返回 0。 */
int HalSensor_SetThermCal(uint16_t adc_low, uint16_t temp_low_x10,
                          uint16_t adc_high, uint16_t temp_high_x10);

#endif
