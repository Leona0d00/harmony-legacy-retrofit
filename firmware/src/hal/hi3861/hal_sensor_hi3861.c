/*
 * Copyright (c) 2026 HDU IoT Application Project
 * Licensed under the Apache License, Version 2.0 (the "License");
 */

#include "hal_sensor.h"
#include "app_config.h"
#include "hal_time.h"

#include <stddef.h>
#include "hi_adc.h"
#include "hi_gpio.h"
#include "hi_io.h"
#include "hi_pwm.h"

#define THERM_SAMPLE_AVG_COUNT  4
#define FAN_PWM_FREQ_DIV        16000U /* 160MHz / 16000 = 10kHz，直流电机静音平滑调速。 */
#define FAN_PWM_BLANKING_MS     15U    /* 采样前瞬停 PWM 15ms，消除共电源拉载压降误差。 */

/* 运行时热敏两点校准参数与本地风扇当前功率（0..100%）。 */
static uint16_t g_calAdcLow      = APP_THERM_CAL_ADC_LOW;
static uint16_t g_calTempLowX10  = APP_THERM_CAL_TEMP_LOW_X10;
static uint16_t g_calAdcHigh     = APP_THERM_CAL_ADC_HIGH;
static uint16_t g_calTempHighX10 = APP_THERM_CAL_TEMP_HIGH_X10;
static uint8_t  g_fanPowerPct    = 0;

/* 按百分比驱动 IO14 PWM5（1..100% 映射到 35..99% 占空比以克服小电机起转死区）。 */
static void ApplyFanPwm(uint8_t pct)
{
    if (pct == 0) {
        (void)hi_pwm_stop(HI_PWM_PORT_PWM5);
        return;
    }
    if (pct > 100) {
        pct = 100;
    }
    {
        uint32_t eff = 35U + ((uint32_t)pct * 64U) / 100U;
        uint16_t duty = (uint16_t)((eff * FAN_PWM_FREQ_DIV) / 100U);
        if (duty < 1U) {
            duty = 1U;
        }
        (void)hi_pwm_start(HI_PWM_PORT_PWM5, duty, (hi_u16)FAN_PWM_FREQ_DIV);
    }
}

/* 将 ADC 原始码值按两点校准参数线性换算为 0.1℃ 温度并限幅到 [0.0, 120.0]℃。 */
static uint16_t ConvertAdcToTempX10(uint16_t adc_raw)
{
    int32_t adc_span = (int32_t)g_calAdcLow - (int32_t)g_calAdcHigh;
    int32_t temp_span = (int32_t)g_calTempHighX10 - (int32_t)g_calTempLowX10;
    int32_t delta_adc = (int32_t)g_calAdcLow - (int32_t)adc_raw;
    int32_t temp_x10;

    if (adc_span == 0) {
        return g_calTempLowX10;
    }
    temp_x10 = (int32_t)g_calTempLowX10 + (delta_adc * temp_span) / adc_span;
    if (temp_x10 < 0) {
        temp_x10 = 0;
    } else if (temp_x10 > 1200) {
        temp_x10 = 1200;
    }
    return (uint16_t)temp_x10;
}

/* 读取指定 ADC 通道并做 4 次均值滤波。 */
static int ReadAdcAvg(hi_adc_channel_index ch, uint16_t *out_avg)
{
    uint32_t sum = 0;
    uint16_t raw = 0;
    int i;

    for (i = 0; i < THERM_SAMPLE_AVG_COUNT; i++) {
        if (hi_adc_read(ch, &raw, HI_ADC_EQU_MODEL_8,
                        HI_ADC_CUR_BAIS_DEFAULT, 0xff) != HI_ERR_SUCCESS) {
            return -1;
        }
        sum += raw;
    }
    *out_avg = (uint16_t)(sum / THERM_SAMPLE_AVG_COUNT);
    return 0;
}

/* 读取单个数字 GPIO 输入电平（0 或 1）。 */
static uint8_t ReadGpioBit(hi_gpio_idx pin)
{
    hi_gpio_value val = HI_GPIO_VALUE0;
    (void)hi_gpio_get_input_val(pin, &val);
    return (val == HI_GPIO_VALUE1) ? 1U : 0U;
}

int HalSensor_Init(void)
{
    hi_gpio_init();

    /* 2 路模拟 ADC 输入取消内部上拉，避免干扰传感器分压电路。 */
    hi_io_set_pull(HI_IO_NAME_GPIO_11, HI_IO_PULL_NONE); /* 热敏 AO (ADC5) */
    hi_io_set_pull(HI_IO_NAME_GPIO_5,  HI_IO_PULL_NONE); /* 光敏 AO (ADC2) */

    /* 触摸 DO (IO7)、声音 DO (IO9)、光敏 DO (IO10)、雨滴 DO (IO13) 设为浮空数字输入。 */
    hi_io_set_func(HI_IO_NAME_GPIO_7, HI_IO_FUNC_GPIO_7_GPIO);
    hi_gpio_set_dir(HI_GPIO_IDX_7, HI_GPIO_DIR_IN);
    hi_io_set_pull(HI_IO_NAME_GPIO_7, HI_IO_PULL_NONE);

    hi_io_set_func(HI_IO_NAME_GPIO_9, HI_IO_FUNC_GPIO_9_GPIO);
    hi_gpio_set_dir(HI_GPIO_IDX_9, HI_GPIO_DIR_IN);
    hi_io_set_pull(HI_IO_NAME_GPIO_9, HI_IO_PULL_NONE);

    hi_io_set_func(HI_IO_NAME_GPIO_10, HI_IO_FUNC_GPIO_10_GPIO);
    hi_gpio_set_dir(HI_GPIO_IDX_10, HI_GPIO_DIR_IN);
    hi_io_set_pull(HI_IO_NAME_GPIO_10, HI_IO_PULL_NONE);

    hi_io_set_func(HI_IO_NAME_GPIO_13, HI_IO_FUNC_GPIO_13_GPIO);
    hi_gpio_set_dir(HI_GPIO_IDX_13, HI_GPIO_DIR_IN);
    hi_io_set_pull(HI_IO_NAME_GPIO_13, HI_IO_PULL_NONE);

    /* 初始化 IO14 为硬件 PWM5 输出，默认停转。 */
    hi_io_set_func(HI_IO_NAME_GPIO_14, HI_IO_FUNC_GPIO_14_PWM5_OUT);
    (void)hi_pwm_init(HI_PWM_PORT_PWM5);
    (void)hi_pwm_stop(HI_PWM_PORT_PWM5);
    g_fanPowerPct = 0;

    return 0;
}

void HalSensor_SetFanPower(uint8_t pct)
{
    if (pct > 100) {
        pct = 100;
    }
    g_fanPowerPct = pct;
    ApplyFanPwm(pct);
}

uint8_t HalSensor_GetFanPower(void)
{
    return g_fanPowerPct;
}

void HalSensor_PollLatch(uint8_t *touch_latched, uint8_t *sound_latched)
{
    if (touch_latched != NULL && ReadGpioBit(HI_GPIO_IDX_7) == 1U) {
        *touch_latched = 1U;
    }
    if (sound_latched != NULL && ReadGpioBit(HI_GPIO_IDX_9) == 0U) {
        *sound_latched = 1U;
    }
}

int HalSensor_SetThermCal(uint16_t adc_low, uint16_t temp_low_x10,
                          uint16_t adc_high, uint16_t temp_high_x10)
{
    if (adc_low == adc_high) {
        return -1;
    }
    g_calAdcLow = adc_low;
    g_calTempLowX10 = temp_low_x10;
    g_calAdcHigh = adc_high;
    g_calTempHighX10 = temp_high_x10;
    return 0;
}

int HalSensor_ReadThermistor(HalSensorSample *out)
{
    uint16_t avg = 0;
    uint8_t saved_fan = g_fanPowerPct;

    if (out == NULL) {
        return -1;
    }

    /* 若风扇正在转动，采样前瞬停 PWM 15ms 等供电轨回稳，消除拉载压降伪温升。 */
    if (saved_fan > 0) {
        (void)hi_pwm_stop(HI_PWM_PORT_PWM5);
        HalTime_SleepMs(FAN_PWM_BLANKING_MS);
    }

    if (ReadAdcAvg(HI_ADC_CHANNEL_5, &avg) != 0) {
        if (saved_fan > 0) {
            ApplyFanPwm(saved_fan);
        }
        out->present = 0;
        return -1;
    }
    (void)ReadAdcAvg(HI_ADC_CHANNEL_2, &out->light_adc);

    if (saved_fan > 0) {
        ApplyFanPwm(saved_fan);
    }

    out->adc_raw = avg;
    out->voltage_mv = (uint16_t)(((uint32_t)avg * 3300U) / (uint32_t)APP_THERM_FULL_3V3_ADC);
    out->temp_x10 = ConvertAdcToTempX10(avg);
    out->present = (avg >= APP_THERM_VALID_MIN_ADC && avg <= APP_THERM_VALID_MAX_ADC) ? 1U : 0U;

    out->touch_do = ReadGpioBit(HI_GPIO_IDX_7);
    out->sound_do = ReadGpioBit(HI_GPIO_IDX_9);
    out->light_do = ReadGpioBit(HI_GPIO_IDX_10);
    out->rain_do  = ReadGpioBit(HI_GPIO_IDX_13);
    out->do_state = out->touch_do;
    return 0;
}
