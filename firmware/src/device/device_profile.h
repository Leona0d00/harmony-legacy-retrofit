/*
 * Copyright (c) 2026 HDU IoT Application Project
 * Licensed under the Apache License, Version 2.0 (the "License");
 */

#ifndef DEVICE_PROFILE_H
#define DEVICE_PROFILE_H

#include <stdint.h>

/* 单个采集点位定义。 */
typedef struct {
    const char *name;
    uint16_t addr;           /* 保持寄存器地址（0 基址）。 */
    uint16_t scale;          /* 缩放因子：工程量 = raw / scale。 */
    uint16_t alarm_max;      /* 告警上限（原始值），0 表示不做告警。 */
} DevicePoint;

/* 执行器总线对象类型。 */
typedef enum {
    ACTUATOR_COIL = 0,       /* 单线圈（FC05 写 / FC01 读回）。 */
    ACTUATOR_REG  = 1,       /* 单保持寄存器（FC06 写 / FC03 读回）。 */
} ActuatorKind;

/* 单个受控执行器定义（同时支持两位式回差开关与比例调速功率输出）。 */
typedef struct {
    const char *name;
    uint8_t slave;
    ActuatorKind kind;
    uint16_t addr;               /* 开关控制地址（线圈 0x0000）。 */
    uint16_t feedback_addr;      /* 开关回读地址。 */
    uint16_t power_reg_addr;     /* 模拟量功率保持寄存器地址（0..100%，FC06 写 / FC03 读）。 */
    uint16_t on_raw;             /* 开启值（线圈为 1）。 */
    uint16_t off_raw;            /* 关闭值（线圈为 0）。 */
    uint16_t failsafe_raw;       /* 失联/故障时的安全回退值。 */
    uint16_t hysteresis_off_raw; /* 两位式回差关断阈值（600 = 60.0℃，与 80.0℃ 构成 20℃ 窗口）。 */
    uint16_t setpoint_raw;       /* 比例调速模式目标设定温度（700 = 70.0℃）。 */
    uint16_t prop_band_raw;      /* 比例带宽度（150 = 15.0℃，超温 15℃ 时输出 100% 功率）。 */
    uint8_t trigger_point_idx;   /* 关联的采集点索引（0 = 温度）。 */
    uint32_t min_interval_ms;    /* 两位式开关最短动作间隔（防抖/保护继电器寿命）。 */
} ActuatorProfile;

/* 单个存量设备的完整档案（采集点 + 执行器）。 */
typedef struct {
    const char *name;
    uint8_t slave;
    uint16_t poll_ms;
    uint8_t point_num;
    const DevicePoint *points;
    uint8_t actuator_num;
    const ActuatorProfile *actuators;
} DeviceProfile;

/* 返回当前启用的设备档案。 */
const DeviceProfile *DeviceProfile_Get(void);

#endif
