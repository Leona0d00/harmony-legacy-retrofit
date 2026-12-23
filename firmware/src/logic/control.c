/*
 * Copyright (c) 2026 HDU IoT Application Project
 * Licensed under the Apache License, Version 2.0 (the "License");
 */

#include "control.h"
#include "hal_time.h"

#include <string.h>

#define WRITE_VERIFY_RETRIES     3
#define RS485_TURNAROUND_MS      30
#define PROP_POWER_DEADBAND_PCT  3

/* 写线圈并带 RS485 帧间隔回读校验；0 成功，-1 回读值不匹配，-2 通信超时。 */
static int WriteCoilAndVerify(const ActuatorProfile *act, const ProtocolOps *proto,
                              uint8_t target_on, int *readback_out)
{
    int attempt;
    int saw_mismatch = 0;

    *readback_out = -1;
    for (attempt = 0; attempt < WRITE_VERIFY_RETRIES; attempt++) {
        uint8_t rb = 0;

        if (attempt > 0) {
            HalTime_SleepMs(RS485_TURNAROUND_MS);
        }
        if (proto->write_coil(act->slave, act->addr, target_on) != 0) {
            continue;
        }
        HalTime_SleepMs(RS485_TURNAROUND_MS);
        if (proto->read_coil(act->slave, act->feedback_addr, &rb) != 0) {
            continue;
        }
        *readback_out = (int)rb;
        if (rb == target_on) {
            return 0;
        }
        saw_mismatch = 1;
    }
    return saw_mismatch ? -1 : -2;
}

/* 写功率保持寄存器（0..100%）并带 RS485 帧间隔回读校验；0 成功，-1 不匹配，-2 超时。 */
static int WritePowerAndVerify(const ActuatorProfile *act, const ProtocolOps *proto,
                               uint8_t power_pct, int *readback_out)
{
    int attempt;
    int saw_mismatch = 0;

    *readback_out = -1;
    for (attempt = 0; attempt < WRITE_VERIFY_RETRIES; attempt++) {
        uint16_t rb = 0;

        if (attempt > 0) {
            HalTime_SleepMs(RS485_TURNAROUND_MS);
        }
        if (proto->write_reg(act->slave, act->power_reg_addr, (uint16_t)power_pct) != 0) {
            continue;
        }
        HalTime_SleepMs(RS485_TURNAROUND_MS);
        if (proto->read_regs(act->slave, act->power_reg_addr, &rb, 1) != 0) {
            continue;
        }
        *readback_out = (int)rb;
        if (rb == (uint16_t)power_pct) {
            return 0;
        }
        saw_mismatch = 1;
    }
    return saw_mismatch ? -1 : -2;
}

/* 执行一次两位式开关驱动（同步将功率寄存器写为 100% 或 0%）。 */
static void ExecuteSwitchDrive(ControlCtx *ctx, const ProtocolOps *proto,
                               uint8_t target_on, const char *reason,
                               uint32_t now_ms, ControlEvent *ev)
{
    int before = (int)ctx->current_on;
    int after = -1;
    int rc = WriteCoilAndVerify(ctx->act, proto, target_on, &after);
    uint8_t target_pwr = target_on ? 100 : 0;

    ctx->last_action_ms = now_ms;
    ctx->has_acted = 1;

    if (rc == 0) {
        ctx->current_on = target_on;
        ctx->power_pct = target_pwr;
        ctx->state = target_on ? CTRL_ACTIVE : CTRL_IDLE;
        /* 同步更新功率寄存器（0% / 100%），便于热模型与看板统一显示功率。 */
        if (ctx->act->power_reg_addr > 0) {
            HalTime_SleepMs(RS485_TURNAROUND_MS);
            (void)proto->write_reg(ctx->act->slave, ctx->act->power_reg_addr, (uint16_t)target_pwr);
        }
    } else {
        ctx->state = CTRL_LOCKOUT;
    }

    if (ev != NULL) {
        ev->triggered  = 1;
        ev->actuator   = ctx->act->name;
        ev->action     = target_on ? "on" : "off";
        ev->reason     = (rc == 0) ? reason : ((rc == -1) ? "verify_mismatch_lockout" : "comm_timeout_lockout");
        ev->before_val = before;
        ev->after_val  = after;
        ev->power_pct  = (int)ctx->power_pct;
        ev->ok         = (rc == 0) ? 1 : 0;
        ev->state      = ctx->state;
    }
}

/* 执行一次比例调速功率驱动（写功率寄存器 0..100%，并同步线圈启停状态）。 */
static void ExecutePropDrive(ControlCtx *ctx, const ProtocolOps *proto,
                             uint8_t target_pwr, const char *reason,
                             uint32_t now_ms, ControlEvent *ev)
{
    int before_pwr = (int)ctx->power_pct;
    int after_pwr = -1;
    uint8_t target_on = (target_pwr > 0) ? 1 : 0;
    int rc = 0;

    /* 若启停状态发生变化，先校验线圈（保留继电器粘连故障保护）。 */
    if (target_on != ctx->current_on) {
        int coil_rb = -1;
        rc = WriteCoilAndVerify(ctx->act, proto, target_on, &coil_rb);
        if (rc != 0) {
            ctx->state = CTRL_LOCKOUT;
            ctx->last_action_ms = now_ms;
            ctx->has_acted = 1;
            if (ev != NULL) {
                ev->triggered  = 1;
                ev->actuator   = ctx->act->name;
                ev->action     = "power";
                ev->reason     = (rc == -1) ? "verify_mismatch_lockout" : "comm_timeout_lockout";
                ev->before_val = before_pwr;
                ev->after_val  = coil_rb;
                ev->power_pct  = (int)ctx->power_pct;
                ev->ok         = 0;
                ev->state      = ctx->state;
            }
            return;
        }
        HalTime_SleepMs(RS485_TURNAROUND_MS);
    }

    rc = WritePowerAndVerify(ctx->act, proto, target_pwr, &after_pwr);
    ctx->last_action_ms = now_ms;
    ctx->has_acted = 1;

    if (rc == 0) {
        ctx->current_on = target_on;
        ctx->power_pct = target_pwr;
        ctx->state = target_on ? CTRL_ACTIVE : CTRL_IDLE;
    } else {
        ctx->state = CTRL_LOCKOUT;
    }

    if (ev != NULL) {
        ev->triggered  = 1;
        ev->actuator   = ctx->act->name;
        ev->action     = "power";
        ev->reason     = (rc == 0) ? reason : ((rc == -1) ? "verify_mismatch_lockout" : "comm_timeout_lockout");
        ev->before_val = before_pwr;
        ev->after_val  = after_pwr;
        ev->power_pct  = (int)ctx->power_pct;
        ev->ok         = (rc == 0) ? 1 : 0;
        ev->state      = ctx->state;
    }
}

void Control_Init(ControlCtx *ctx, const ActuatorProfile *act, CtrlMode init_mode)
{
    memset(ctx, 0, sizeof(*ctx));
    ctx->act = act;
    ctx->mode = init_mode;
    ctx->state = CTRL_IDLE;
}

const char *Control_StateStr(CtrlState state)
{
    switch (state) {
        case CTRL_ACTIVE:  return "ACTIVE";
        case CTRL_LOCKOUT: return "LOCKOUT";
        default:           return "IDLE";
    }
}

const char *Control_ModeStr(CtrlMode mode)
{
    switch (mode) {
        case CTRL_MODE_AUTO:   return "auto";
        case CTRL_MODE_PROP:   return "prop";
        case CTRL_MODE_MANUAL: return "manual";
        default:               return "readonly";
    }
}

void Control_SetMode(ControlCtx *ctx, CtrlMode mode)
{
    if (ctx != NULL) {
        ctx->mode = mode;
    }
}

void Control_ResetLockout(ControlCtx *ctx)
{
    if (ctx != NULL && ctx->state == CTRL_LOCKOUT) {
        ctx->state = ctx->current_on ? CTRL_ACTIVE : CTRL_IDLE;
    }
}

void Control_Step(ControlCtx *ctx, const ProtocolOps *proto,
                  uint16_t sensor_raw, uint16_t alarm_max,
                  uint32_t now_ms, ControlEvent *ev)
{
    if (ev != NULL) {
        memset(ev, 0, sizeof(*ev));
    }
    if (ctx == NULL || ctx->act == NULL || proto == NULL || alarm_max == 0) {
        return;
    }
    if (ctx->state == CTRL_LOCKOUT) {
        return;
    }

    if (ctx->mode == CTRL_MODE_AUTO) {
        if (ctx->has_acted && (now_ms - ctx->last_action_ms) < ctx->act->min_interval_ms) {
            return;
        }
        if (ctx->state == CTRL_IDLE && sensor_raw >= alarm_max) {
            ExecuteSwitchDrive(ctx, proto, 1, "over_limit", now_ms, ev);
        } else if (ctx->state == CTRL_ACTIVE && sensor_raw <= ctx->act->hysteresis_off_raw) {
            ExecuteSwitchDrive(ctx, proto, 0, "recovered", now_ms, ev);
        }
    } else if (ctx->mode == CTRL_MODE_PROP) {
        /* 比例调速控制律：P = clamp(round(max(0, T - T_set) / prop_band * 100), 0, 100)。 */
        uint8_t target_pwr = 0;
        int diff;

        if (sensor_raw > ctx->act->setpoint_raw && ctx->act->prop_band_raw > 0) {
            uint32_t delta = (uint32_t)(sensor_raw - ctx->act->setpoint_raw);
            uint32_t pct = (delta * 100U + (ctx->act->prop_band_raw / 2U)) / ctx->act->prop_band_raw;
            target_pwr = (pct >= 100U) ? 100 : (uint8_t)pct;
        }
        diff = (int)target_pwr - (int)ctx->power_pct;
        if (diff < 0) {
            diff = -diff;
        }
        /* 仅当功率变化超过死区（或启停边界 0/100 切换）时下发，避免总线高频抖动。 */
        if (diff >= PROP_POWER_DEADBAND_PCT ||
            (target_pwr == 0 && ctx->power_pct != 0) ||
            (target_pwr == 100 && ctx->power_pct != 100)) {
            ExecutePropDrive(ctx, proto, target_pwr, "prop_adjust", now_ms, ev);
        }
    }
}

void Control_ManualSet(ControlCtx *ctx, const ProtocolOps *proto,
                       uint8_t target_on, uint32_t now_ms, ControlEvent *ev)
{
    if (ev != NULL) {
        memset(ev, 0, sizeof(*ev));
    }
    if (ctx == NULL || ctx->act == NULL || proto == NULL) {
        return;
    }
    if (ctx->mode != CTRL_MODE_MANUAL || ctx->state == CTRL_LOCKOUT) {
        return;
    }
    ExecuteSwitchDrive(ctx, proto, target_on ? 1 : 0, "manual_cmd", now_ms, ev);
}

void Control_Failsafe(ControlCtx *ctx, const ProtocolOps *proto,
                      uint32_t now_ms, ControlEvent *ev)
{
    uint8_t safe_on;

    if (ev != NULL) {
        memset(ev, 0, sizeof(*ev));
    }
    if (ctx == NULL || ctx->act == NULL || proto == NULL) {
        return;
    }
    if (ctx->mode == CTRL_MODE_READONLY || (!ctx->current_on && ctx->power_pct == 0)) {
        return;
    }
    safe_on = (ctx->act->failsafe_raw != 0) ? 1 : 0;
    ExecuteSwitchDrive(ctx, proto, safe_on, "comm_failsafe", now_ms, ev);
}

void Control_ManualSetPower(ControlCtx *ctx, const ProtocolOps *proto,
                            uint8_t target_pct, uint32_t now_ms, ControlEvent *ev)
{
    if (ev != NULL) {
        memset(ev, 0, sizeof(*ev));
    }
    if (ctx == NULL || ctx->act == NULL || proto == NULL) {
        return;
    }
    if (ctx->mode != CTRL_MODE_MANUAL || ctx->state == CTRL_LOCKOUT) {
        return;
    }
    if (target_pct > 100U) {
        target_pct = 100U;
    }
    ExecutePropDrive(ctx, proto, target_pct, "manual_power", now_ms, ev);
}
