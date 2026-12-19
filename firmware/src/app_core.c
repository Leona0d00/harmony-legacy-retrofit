/*
 * Copyright (c) 2026 HDU IoT Application Project
 * Licensed under the Apache License, Version 2.0 (the "License");
 */

#include <stdio.h>
#include <string.h>

#include "app_core.h"
#include "app_config.h"
#include "alarm.h"
#include "control.h"
#include "device_profile.h"
#include "hal_net.h"
#include "hal_time.h"
#include "modbus_rtu.h"

#define MAX_POINTS_BATCH       16
#define FAILSAFE_FAIL_STREAK   3

/* 当前设备档案与执行器控制上下文（供下行命令回调访问）。 */
static const DeviceProfile *g_dev = NULL;
static const ProtocolOps *g_proto = NULL;
static ControlCtx g_ctrl;
static int g_hasCtrl = 0;

/* 将 ControlEvent 组装为审计 JSON 并发布到 action 主题。 */
static void PublishAction(const ControlEvent *ev)
{
    char payload[256];

    if (ev == NULL || !ev->triggered) {
        return;
    }
    (void)snprintf(payload, sizeof(payload),
                   "{\"device\":\"%s\",\"actuator\":\"%s\",\"action\":\"%s\","
                   "\"reason\":\"%s\",\"before\":%d,\"after\":%d,"
                   "\"power\":%d,\"ok\":%d,\"state\":\"%s\",\"mode\":\"%s\"}",
                   g_dev->name, ev->actuator, ev->action, ev->reason,
                   ev->before_val, ev->after_val, ev->power_pct, ev->ok,
                   Control_StateStr(ev->state), Control_ModeStr(g_ctrl.mode));
    printf("[project] action: %s\n", payload);
    (void)HalNet_MqttPublish(APP_MQTT_TOPIC_ACTION, payload);
}

/* 上报单点采集结果与阈值告警状态。 */
static void ReportPoint(const DevicePoint *point, uint16_t raw)
{
    int alarm = Alarm_Check(raw, point->alarm_max);
    char payload[160];

    (void)snprintf(payload, sizeof(payload),
                   "{\"device\":\"%s\",\"point\":\"%s\",\"raw\":%d,"
                   "\"scale\":%d,\"alarm\":%d}",
                   g_dev->name, point->name, (int)raw, (int)point->scale, alarm);
    if (alarm != 0) {
        printf("[project] alarm: %s=%d\n", point->name, (int)raw);
        (void)HalNet_MqttPublish(APP_MQTT_TOPIC_ALARM, payload);
    } else {
        (void)HalNet_MqttPublish(APP_MQTT_TOPIC_REPORT, payload);
    }
}

/* 上报启动报文，包含当前模式与控制状态。 */
static void ReportBoot(void)
{
    char payload[160];
    const char *mode_s = g_hasCtrl ? Control_ModeStr(g_ctrl.mode) : "readonly";
    const char *state_s = g_hasCtrl ? Control_StateStr(g_ctrl.state) : "IDLE";

    (void)snprintf(payload, sizeof(payload),
                   "{\"device\":\"%s\",\"ip\":\"%s\",\"boot\":1,"
                   "\"mode\":\"%s\",\"state\":\"%s\"}",
                   g_dev->name, HalNet_GetIp(), mode_s, state_s);
    if (HalNet_MqttPublish(APP_MQTT_TOPIC_REPORT, payload) == 0) {
        printf("[project] boot report sent: %s\n", payload);
    } else {
        printf("[project] boot report failed\n");
    }
}

/* 上报周期心跳，携带在线时长、模式与执行器状态。 */
static void ReportHeartbeat(uint32_t uptime_s)
{
    char payload[192];
    const char *mode_s = g_hasCtrl ? Control_ModeStr(g_ctrl.mode) : "readonly";
    const char *state_s = g_hasCtrl ? Control_StateStr(g_ctrl.state) : "IDLE";
    int coil_on = g_hasCtrl ? (int)g_ctrl.current_on : 0;
    int pwr_pct = g_hasCtrl ? (int)g_ctrl.power_pct : 0;

    (void)snprintf(payload, sizeof(payload),
                   "{\"device\":\"%s\",\"ip\":\"%s\",\"uptime\":%u,"
                   "\"mode\":\"%s\",\"state\":\"%s\",\"coil\":%d,\"power\":%d}",
                   g_dev->name, HalNet_GetIp(), (unsigned int)uptime_s,
                   mode_s, state_s, coil_on, pwr_pct);
    (void)HalNet_MqttPublish(APP_MQTT_TOPIC_REPORT, payload);
}

/* 白名单解析下行控制命令，仅处理 mode / actuator / reset_lockout 三类指令。 */
static void OnDownlinkCmd(const char *topic, const char *payload)
{
    ControlEvent ev;
    uint32_t now_ms = HalTime_NowMs();

    (void)topic;
    if (!g_hasCtrl || payload == NULL) {
        return;
    }
    printf("[project] cmd recv: %s\n", payload);

    if (strstr(payload, "\"cmd\":\"mode\"") != NULL ||
        strstr(payload, "\"cmd\": \"mode\"") != NULL) {
        if (strstr(payload, "\"auto\"") != NULL) {
            Control_SetMode(&g_ctrl, CTRL_MODE_AUTO);
        } else if (strstr(payload, "\"prop\"") != NULL) {
            Control_SetMode(&g_ctrl, CTRL_MODE_PROP);
        } else if (strstr(payload, "\"manual\"") != NULL) {
            Control_SetMode(&g_ctrl, CTRL_MODE_MANUAL);
        } else if (strstr(payload, "\"readonly\"") != NULL) {
            Control_SetMode(&g_ctrl, CTRL_MODE_READONLY);
        }
        ReportHeartbeat(now_ms / 1000U);
    } else if (strstr(payload, "reset_lockout") != NULL) {
        Control_ResetLockout(&g_ctrl);
        ReportHeartbeat(now_ms / 1000U);
    } else if (strstr(payload, "\"cmd\":\"actuator\"") != NULL ||
               strstr(payload, "\"cmd\": \"actuator\"") != NULL) {
        uint8_t on = (strstr(payload, ":1") != NULL || strstr(payload, ": 1") != NULL) ? 1 : 0;
        Control_ManualSet(&g_ctrl, g_proto, on, now_ms, &ev);
        PublishAction(&ev);
    }
}

void AppCore_Run(const AppRuntimeCfg *cfg)
{
    HalNetConfig net_cfg;
    uint32_t poll_ms;
    uint32_t last_hb_ms;
    uint8_t fail_streak = 0;
    uint16_t raw_buf[MAX_POINTS_BATCH];

    g_proto = &g_modbusRtuOps;
    g_dev = DeviceProfile_Get();
    poll_ms = (cfg->poll_ms_override > 0) ? cfg->poll_ms_override : g_dev->poll_ms;

    if (g_dev->actuator_num > 0 && g_dev->actuators != NULL) {
        CtrlMode init_mode = cfg->control_enable ? CTRL_MODE_AUTO : CTRL_MODE_READONLY;
        Control_Init(&g_ctrl, &g_dev->actuators[0], init_mode);
        g_hasCtrl = 1;
    }

    printf("[project] device=%s protocol=%s points=%u actuators=%u mode=%s poll_ms=%u\n",
           g_dev->name, g_proto->name, (unsigned int)g_dev->point_num,
           (unsigned int)g_dev->actuator_num,
           g_hasCtrl ? Control_ModeStr(g_ctrl.mode) : "readonly",
           (unsigned int)poll_ms);

    if (g_proto->init(cfg->serial_port, cfg->baudrate) != 0) {
        printf("[project] serial init failed (port=%s)\n",
               cfg->serial_port ? cfg->serial_port : "UART1");
    }
    if (HalNet_ConnectWifi() != 0) {
        printf("[project] network connect failed\n");
    }

    net_cfg.broker_ip   = cfg->broker_ip;
    net_cfg.broker_port = cfg->broker_port;
    net_cfg.client_id   = APP_MQTT_CLIENT_ID;
    net_cfg.username    = APP_MQTT_USERNAME;
    net_cfg.password    = APP_MQTT_PASSWORD;
    net_cfg.cmd_topic   = APP_MQTT_TOPIC_CMD;

    if (HalNet_MqttInit(&net_cfg, OnDownlinkCmd) != 0) {
        printf("[project] mqtt init failed (%s:%u)\n", cfg->broker_ip, cfg->broker_port);
    } else {
        ReportBoot();
    }

    last_hb_ms = HalTime_NowMs();

    while (1) {
        uint32_t loop_start = HalTime_NowMs();
        uint8_t i;

        /* 优先处理下行控制命令。 */
        HalNet_MqttPoll(50);

        /* 连续地址合并为一次 FC03 批量读，降低 RS485 总线占用与轮询延迟。 */
        if (g_dev->point_num > 0 && g_dev->point_num <= MAX_POINTS_BATCH &&
            g_proto->read_regs(g_dev->slave, g_dev->points[0].addr,
                               raw_buf, g_dev->point_num) == 0) {
            fail_streak = 0;
            for (i = 0; i < g_dev->point_num; i++) {
                ReportPoint(&g_dev->points[i], raw_buf[i]);
            }
            if (g_hasCtrl) {
                uint8_t idx = g_ctrl.act->trigger_point_idx;
                if (idx < g_dev->point_num) {
                    ControlEvent ev;
                    Control_Step(&g_ctrl, g_proto, raw_buf[idx],
                                 g_dev->points[idx].alarm_max,
                                 HalTime_NowMs(), &ev);
                    PublishAction(&ev);
                }
            }
        } else {
            fail_streak++;
            if (g_hasCtrl && fail_streak == FAILSAFE_FAIL_STREAK) {
                ControlEvent ev;
                Control_Failsafe(&g_ctrl, g_proto, HalTime_NowMs(), &ev);
                PublishAction(&ev);
            }
        }

#if (APP_HEARTBEAT_S > 0)
        if ((HalTime_NowMs() - last_hb_ms) >= (uint32_t)APP_HEARTBEAT_S * 1000U) {
            last_hb_ms = HalTime_NowMs();
            ReportHeartbeat(last_hb_ms / 1000U);
        }
#endif

        {
            uint32_t elapsed = HalTime_NowMs() - loop_start;
            if (elapsed < poll_ms) {
                HalTime_SleepMs(poll_ms - elapsed);
            }
        }
    }
}
