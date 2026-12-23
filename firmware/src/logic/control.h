/*
 * Copyright (c) 2026 HDU IoT Application Project
 * Licensed under the Apache License, Version 2.0 (the "License");
 */

#ifndef CONTROL_H
#define CONTROL_H

#include <stdint.h>

#include "device_profile.h"
#include "protocol_if.h"

/* 执行器控制状态机状态。 */
typedef enum {
    CTRL_IDLE    = 0,
    CTRL_ACTIVE  = 1,
    CTRL_LOCKOUT = 2,
} CtrlState;

/* 节点运行模式：
 * - READONLY: 只读采集安全边界；
 * - AUTO:     两位式回差开关（>=80℃ 满功率开，<=60℃ 关，20℃ 窗口）；
 * - PROP:     比例调速恒温（功率与 max(0, T - T_set) 成正比，0..100%）；
 * - MANUAL:   人工手动控制。 */
typedef enum {
    CTRL_MODE_READONLY = 0,
    CTRL_MODE_AUTO     = 1,
    CTRL_MODE_MANUAL   = 2,
    CTRL_MODE_PROP     = 3,
} CtrlMode;

/* 控制动作审计事件，产生动作或锁定时上报到 action 主题。 */
typedef struct {
    int triggered;
    const char *actuator;
    const char *action;
    const char *reason;
    int before_val;
    int after_val;
    int power_pct;
    int ok;
    CtrlState state;
} ControlEvent;

/* 单个执行器的运行期控制上下文。 */
typedef struct {
    const ActuatorProfile *act;
    CtrlMode mode;
    CtrlState state;
    uint8_t current_on;
    uint8_t power_pct;       /* 当前实时输出功率（0..100%）。 */
    uint32_t last_action_ms;
    int has_acted;
} ControlCtx;

void Control_Init(ControlCtx *ctx, const ActuatorProfile *act, CtrlMode init_mode);
const char *Control_StateStr(CtrlState state);
const char *Control_ModeStr(CtrlMode mode);
void Control_SetMode(ControlCtx *ctx, CtrlMode mode);
void Control_ResetLockout(ControlCtx *ctx);

/* 根据当前模式（auto 两位式回差 / prop 比例调速）执行一步闭环控制。 */
void Control_Step(ControlCtx *ctx, const ProtocolOps *proto,
                  uint16_t sensor_raw, uint16_t alarm_max,
                  uint32_t now_ms, ControlEvent *ev);

/* 手动模式下直接驱动执行器开关（0% / 100%）。 */
void Control_ManualSet(ControlCtx *ctx, const ProtocolOps *proto,
                       uint8_t target_on, uint32_t now_ms, ControlEvent *ev);

/* 手动模式下直接设定执行器连续功率（0..100%）。 */
void Control_ManualSetPower(ControlCtx *ctx, const ProtocolOps *proto,
                            uint8_t target_pct, uint32_t now_ms, ControlEvent *ev);

/* 失联或连续采集失败时尝试将执行器拉回安全态（0% / OFF）。 */
void Control_Failsafe(ControlCtx *ctx, const ProtocolOps *proto,
                      uint32_t now_ms, ControlEvent *ev);

#endif
