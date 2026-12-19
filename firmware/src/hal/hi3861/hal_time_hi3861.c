/*
 * Copyright (c) 2026 HDU IoT Application Project
 * Licensed under the Apache License, Version 2.0 (the "License");
 */

#include "hal_time.h"
#include "cmsis_os2.h"

void HalTime_SleepMs(uint32_t ms)
{
    uint32_t freq = osKernelGetTickFreq();
    uint32_t ticks;

    if (freq == 0) {
        freq = 100;
    }
    ticks = (uint32_t)(((uint64_t)ms * freq + 999ULL) / 1000ULL);
    if (ms > 0 && ticks == 0) {
        ticks = 1;
    }
    (void)osDelay(ticks);
}

uint32_t HalTime_NowMs(void)
{
    uint32_t freq = osKernelGetTickFreq();
    uint32_t ticks = osKernelGetTickCount();

    if (freq == 0) {
        freq = 100;
    }
    return (uint32_t)(((uint64_t)ticks * 1000ULL) / freq);
}
