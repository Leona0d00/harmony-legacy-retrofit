/*
 * Copyright (c) 2026 HDU IoT Application Project
 * Licensed under the Apache License, Version 2.0 (the "License");
 */

#include "hal_sensor.h"
#include "app_config.h"

#include <stddef.h>
#include "hi_adc.h"
#include "hi_gpio.h"
#include "hi_io.h"

#define THERM_SAMPLE_AVG_COUNT  4

/* 运行时热敏两点校准参数，默认取自 app_config.h，支持经 AT+CAL 在线微调。 */
static uint16_t g_calAdcLow      = APP_THERM_CAL_ADC_LOW;
static uint16_t g_calTempLowX10  = APP_THERM_CAL_TEMP_LOW_X10;
static uint16_t g_calAdcHigh     = APP_THERM_CAL_ADC_HIGH;
static uint16_t g_calTempHighX10 = APP_THERM_CAL_TEMP_HIGH_X10;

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

int HalSensor_Init(void)
{
    hi_gpio_init();
    /* AO 取消内部上拉避免干扰热敏分压电路；DO 设为浮空数字输入。 */
    hi_io_set_pull(APP_THERM_AO_PIN, HI_IO_PULL_NONE);
    hi_io_set_func(APP_THERM_DO_PIN, APP_THERM_DO_GPIO_FUN);
    hi_gpio_set_dir(APP_THERM_DO_PIN, HI_GPIO_DIR_IN);
    hi_io_set_pull(APP_THERM_DO_PIN, HI_IO_PULL_NONE);
    return 0;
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
    uint32_t sum = 0;
    uint16_t raw = 0;
    uint16_t avg;
    hi_gpio_value do_val = HI_GPIO_VALUE0;
    int i;

    if (out == NULL) {
        return -1;
    }

    for (i = 0; i < THERM_SAMPLE_AVG_COUNT; i++) {
        if (hi_adc_read(APP_THERM_ADC_CHANNEL, &raw,
                        HI_ADC_EQU_MODEL_8, HI_ADC_CUR_BAIS_DEFAULT, 0xff) != HI_ERR_SUCCESS) {
            out->present = 0;
            return -1;
        }
        sum += raw;
    }
    avg = (uint16_t)(sum / THERM_SAMPLE_AVG_COUNT);

    (void)hi_gpio_get_input_val(APP_THERM_DO_PIN, &do_val);

    out->adc_raw = avg;
    out->voltage_mv = (uint16_t)(((uint32_t)avg * 3300U) / (uint32_t)APP_THERM_FULL_3V3_ADC);
    out->do_state = (do_val == HI_GPIO_VALUE1) ? 1U : 0U;
    out->temp_x10 = ConvertAdcToTempX10(avg);
    out->present = (avg >= APP_THERM_VALID_MIN_ADC && avg <= APP_THERM_VALID_MAX_ADC) ? 1U : 0U;
    return 0;
}
