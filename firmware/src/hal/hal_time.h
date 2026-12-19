/*
 * Copyright (c) 2026 HDU IoT Application Project
 * Licensed under the Apache License, Version 2.0 (the "License");
 */

#ifndef HAL_TIME_H
#define HAL_TIME_H

#include <stdint.h>

/* 休眠指定毫秒数（Hi3861 侧自动按 tick 频率换算，避免把 ms 当 tick）。 */
void HalTime_SleepMs(uint32_t ms);

/* 返回系统启动以来的单调毫秒计数。 */
uint32_t HalTime_NowMs(void);

#endif
