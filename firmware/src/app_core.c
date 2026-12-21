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
#include "hal_sensor.h"
#include "hal_shell.h"
#include "hal_time.h"
#include "modbus_rtu.h"

#define MAX_POINTS_BATCH       16
#define FAILSAFE_FAIL_STREAK   3

/* 采集数据源策略：auto 自动探测切换；rs485 仅 Modbus 总线；thermistor 仅本地热敏。 */
typedef enum {
    SRC_POLICY_AUTO = 0,
    SRC_POLICY_RS485 = 1,
    SRC_POLICY_THERMISTOR = 2
} SensorSourcePolicy;

/* 当前设备档案、执行器控制上下文与数据源状态（供下行命令回调共享）。 */
static const DeviceProfile *g_dev = NULL;
static const ProtocolOps *g_proto = NULL;
static ControlCtx g_ctrl;
static int g_hasCtrl = 0;
static SensorSourcePolicy g_srcPolicy = SRC_POLICY_AUTO;
static const char *g_activeSource = "rs485";

/* 将数据源策略枚举转换为协议字符串。 */
static const char *SourcePolicyStr(SensorSourcePolicy p)
{
    if (p == SRC_POLICY_RS485) {
        return "rs485";
    }
    if (p == SRC_POLICY_THERMISTOR) {
        return "thermistor";
    }
    return "auto";
}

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

/* 上报单点采集结果与阈值告警状态，携带当前数据来源标识。 */
static void ReportPointWithSource(const char *name, uint16_t raw,
                                  uint16_t scale, uint16_t alarm_max,
                                  const char *source)
{
    int alarm = Alarm_Check(raw, alarm_max);
    char payload[192];

    (void)snprintf(payload, sizeof(payload),
                   "{\"device\":\"%s\",\"point\":\"%s\",\"raw\":%d,"
                   "\"scale\":%d,\"alarm\":%d,\"source\":\"%s\"}",
                   g_dev->name, name, (int)raw, (int)scale, alarm, source);
    if (alarm != 0) {
        printf("[project] alarm: %s=%d (%s)\n", name, (int)raw, source);
        (void)HalNet_MqttPublish(APP_MQTT_TOPIC_ALARM, payload);
    } else {
        (void)HalNet_MqttPublish(APP_MQTT_TOPIC_REPORT, payload);
    }
}

/* 上报本地热敏传感器的温度、ADC 原始值、电压与 DO 比较器状态（不触发执行器）。 */
static void ReportThermistorSample(const HalSensorSample *s)
{
    ReportPointWithSource("温度", s->temp_x10, 10, APP_THERM_ALARM_MAX_X10, "thermistor");
    ReportPointWithSource("therm_adc", s->adc_raw, 1, 0, "thermistor");
    ReportPointWithSource("therm_mv", s->voltage_mv, 1, 0, "thermistor");
    ReportPointWithSource("therm_do", s->do_state, 1, 0, "thermistor");
}

/* 上报启动报文，包含当前模式、控制状态与数据源策略。 */
static void ReportBoot(void)
{
    char payload[224];
    const char *mode_s = g_hasCtrl ? Control_ModeStr(g_ctrl.mode) : "readonly";
    const char *state_s = g_hasCtrl ? Control_StateStr(g_ctrl.state) : "IDLE";

    (void)snprintf(payload, sizeof(payload),
                   "{\"device\":\"%s\",\"ip\":\"%s\",\"boot\":1,"
                   "\"mode\":\"%s\",\"state\":\"%s\","
                   "\"source_policy\":\"%s\",\"active_source\":\"%s\"}",
                   g_dev->name, HalNet_GetIp(), mode_s, state_s,
                   SourcePolicyStr(g_srcPolicy), g_activeSource);
    if (HalNet_MqttPublish(APP_MQTT_TOPIC_REPORT, payload) == 0) {
        printf("[project] boot report sent: %s\n", payload);
    } else {
        printf("[project] boot report failed\n");
    }
}

/* 上报周期心跳，携带在线时长、模式、执行器状态与当前数据源。 */
static void ReportHeartbeat(uint32_t uptime_s)
{
    char payload[256];
    const char *mode_s = g_hasCtrl ? Control_ModeStr(g_ctrl.mode) : "readonly";
    const char *state_s = g_hasCtrl ? Control_StateStr(g_ctrl.state) : "IDLE";
    int coil_on = g_hasCtrl ? (int)g_ctrl.current_on : 0;
    int pwr_pct = g_hasCtrl ? (int)g_ctrl.power_pct : 0;
    int act_bypass = (strcmp(g_activeSource, "thermistor") == 0) ? 1 : 0;

    (void)snprintf(payload, sizeof(payload),
                   "{\"device\":\"%s\",\"ip\":\"%s\",\"uptime\":%u,"
                   "\"mode\":\"%s\",\"state\":\"%s\",\"coil\":%d,\"power\":%d,"
                   "\"source_policy\":\"%s\",\"active_source\":\"%s\","
                   "\"actuator_bypassed\":%d}",
                   g_dev->name, HalNet_GetIp(), (unsigned int)uptime_s,
                   mode_s, state_s, coil_on, pwr_pct,
                   SourcePolicyStr(g_srcPolicy), g_activeSource, act_bypass);
    (void)HalNet_MqttPublish(APP_MQTT_TOPIC_REPORT, payload);
}

/* 白名单解析下行控制命令，处理 mode / source / actuator / reset_lockout 四类指令。 */
static void OnDownlinkCmd(const char *topic, const char *payload)
{
    ControlEvent ev;
    uint32_t now_ms = HalTime_NowMs();

    (void)topic;
    if (payload == NULL) {
        return;
    }
    printf("[project] cmd recv: %s\n", payload);

    if (strstr(payload, "\"cmd\":\"source\"") != NULL ||
        strstr(payload, "\"cmd\": \"source\"") != NULL) {
        if (strstr(payload, "\"thermistor\"") != NULL) {
            g_srcPolicy = SRC_POLICY_THERMISTOR;
            g_activeSource = "thermistor";
        } else if (strstr(payload, "\"rs485\"") != NULL) {
            g_srcPolicy = SRC_POLICY_RS485;
            g_activeSource = "rs485";
        } else if (strstr(payload, "\"auto\"") != NULL) {
            g_srcPolicy = SRC_POLICY_AUTO;
        }
        printf("[project] source policy -> %s\n", SourcePolicyStr(g_srcPolicy));
        ReportHeartbeat(now_ms / 1000U);
        return;
    }

    if (!g_hasCtrl) {
        return;
    }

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
        /* 热敏模式下执行器逻辑已架空，忽略手动写线圈指令以免误触发总线超时。 */
        if (strcmp(g_activeSource, "thermistor") == 0) {
            printf("[project] actuator bypassed in thermistor mode\n");
            ReportHeartbeat(now_ms / 1000U);
            return;
        }
        {
            uint8_t on = (strstr(payload, ":1") != NULL || strstr(payload, ": 1") != NULL) ? 1 : 0;
            Control_ManualSet(&g_ctrl, g_proto, on, now_ms, &ev);
            PublishAction(&ev);
        }
    }
}

/* Shell 回调：格式化节点运行状态供 AT+STATUS 输出。 */
static int ShellGetStatus(char *buf, int buf_len)
{
    const char *mode_s = g_hasCtrl ? Control_ModeStr(g_ctrl.mode) : "readonly";
    const char *state_s = g_hasCtrl ? Control_StateStr(g_ctrl.state) : "IDLE";
    int bypass = (strcmp(g_activeSource, "thermistor") == 0) ? 1 : 0;

    if (buf == NULL || buf_len <= 0 || g_dev == NULL) {
        return -1;
    }
    (void)snprintf(buf, (size_t)buf_len,
                   "ip=%s,policy=%s,active=%s,mode=%s,state=%s,coil=%d,pwr=%d,bypass=%d",
                   HalNet_GetIp(), SourcePolicyStr(g_srcPolicy), g_activeSource,
                   mode_s, state_s,
                   g_hasCtrl ? (int)g_ctrl.current_on : 0,
                   g_hasCtrl ? (int)g_ctrl.power_pct : 0,
                   bypass);
    return 0;
}

/* Shell 回调：即时采样热敏传感器供 AT+READ 输出。 */
static int ShellReadSensor(char *buf, int buf_len)
{
    HalSensorSample s;
    if (buf == NULL || buf_len <= 0) {
        return -1;
    }
    if (HalSensor_ReadThermistor(&s) != 0) {
        (void)snprintf(buf, (size_t)buf_len, "not_available");
        return 0;
    }
    (void)snprintf(buf, (size_t)buf_len,
                   "temp=%u.%uC,adc=%u,mv=%u,do=%u,present=%u",
                   (unsigned int)(s.temp_x10 / 10U),
                   (unsigned int)(s.temp_x10 % 10U),
                   (unsigned int)s.adc_raw,
                   (unsigned int)s.voltage_mv,
                   (unsigned int)s.do_state,
                   (unsigned int)s.present);
    return 0;
}

/* Shell 回调：经串口命令切换数据源策略并立即同步心跳。 */
static int ShellSetSource(const char *src_name)
{
    if (src_name == NULL) {
        return -1;
    }
    if (strcmp(src_name, "auto") == 0) {
        g_srcPolicy = SRC_POLICY_AUTO;
    } else if (strcmp(src_name, "rs485") == 0) {
        g_srcPolicy = SRC_POLICY_RS485;
        g_activeSource = "rs485";
    } else if (strcmp(src_name, "thermistor") == 0) {
        g_srcPolicy = SRC_POLICY_THERMISTOR;
        g_activeSource = "thermistor";
    } else {
        return -1;
    }
    ReportHeartbeat(HalTime_NowMs() / 1000U);
    return 0;
}

/* Shell 回调：经串口命令切换控制模式并立即同步心跳。 */
static int ShellSetMode(const char *mode_name)
{
    if (!g_hasCtrl || mode_name == NULL) {
        return -1;
    }
    if (strcmp(mode_name, "readonly") == 0) {
        Control_SetMode(&g_ctrl, CTRL_MODE_READONLY);
    } else if (strcmp(mode_name, "auto") == 0) {
        Control_SetMode(&g_ctrl, CTRL_MODE_AUTO);
    } else if (strcmp(mode_name, "prop") == 0) {
        Control_SetMode(&g_ctrl, CTRL_MODE_PROP);
    } else if (strcmp(mode_name, "manual") == 0) {
        Control_SetMode(&g_ctrl, CTRL_MODE_MANUAL);
    } else {
        return -1;
    }
    ReportHeartbeat(HalTime_NowMs() / 1000U);
    return 0;
}

/* Shell 回调：解除执行器 LOCKOUT 锁定状态。 */
static int ShellResetLockout(void)
{
    if (!g_hasCtrl) {
        return -1;
    }
    Control_ResetLockout(&g_ctrl);
    ReportHeartbeat(HalTime_NowMs() / 1000U);
    return 0;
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

    (void)HalSensor_Init();
    {
        HalShellCallbacks shell_cbs;
        shell_cbs.get_status    = ShellGetStatus;
        shell_cbs.read_sensor   = ShellReadSensor;
        shell_cbs.set_source    = ShellSetSource;
        shell_cbs.set_mode      = ShellSetMode;
        shell_cbs.reset_lockout = ShellResetLockout;
        shell_cbs.set_therm_cal = HalSensor_SetThermCal;
        if (HalShell_Init(&shell_cbs) == 0) {
            printf("[project] AT shell ready (try AT+SHHELP)\n");
        }
    }

    printf("[project] device=%s protocol=%s points=%u actuators=%u mode=%s src=%s poll_ms=%u\n",
           g_dev->name, g_proto->name, (unsigned int)g_dev->point_num,
           (unsigned int)g_dev->actuator_num,
           g_hasCtrl ? Control_ModeStr(g_ctrl.mode) : "readonly",
           SourcePolicyStr(g_srcPolicy),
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
        int rs485_ok = 0;

        /* 优先处理下行控制命令。 */
        HalNet_MqttPoll(50);

        if (g_srcPolicy == SRC_POLICY_THERMISTOR) {
            HalSensorSample sample;
            g_activeSource = "thermistor";
            if (HalSensor_ReadThermistor(&sample) == 0) {
                fail_streak = 0;
                ReportThermistorSample(&sample);
            }
        } else {
            /* 连续地址合并为一次 FC03 批量读，降低 RS485 总线占用与轮询延迟。 */
            if (g_dev->point_num > 0 && g_dev->point_num <= MAX_POINTS_BATCH &&
                g_proto->read_regs(g_dev->slave, g_dev->points[0].addr,
                                   raw_buf, g_dev->point_num) == 0) {
                rs485_ok = 1;
                g_activeSource = "rs485";
                fail_streak = 0;
                for (i = 0; i < g_dev->point_num; i++) {
                    ReportPointWithSource(g_dev->points[i].name, raw_buf[i],
                                          g_dev->points[i].scale,
                                          g_dev->points[i].alarm_max, "rs485");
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
            }

            /* 自动模式下 RS485 无应答时，若检测到热敏模块在位则无缝切换并架空执行器。 */
            if (!rs485_ok && g_srcPolicy == SRC_POLICY_AUTO) {
                HalSensorSample sample;
                if (HalSensor_ReadThermistor(&sample) == 0 && sample.present) {
                    if (strcmp(g_activeSource, "thermistor") != 0) {
                        g_activeSource = "thermistor";
                        printf("[project] auto switched to local thermistor (adc=%u)\n",
                               (unsigned int)sample.adc_raw);
                        ReportHeartbeat(HalTime_NowMs() / 1000U);
                    }
                    fail_streak = 0;
                    ReportThermistorSample(&sample);
                } else {
                    g_activeSource = "rs485";
                    fail_streak++;
                    if (g_hasCtrl && fail_streak == FAILSAFE_FAIL_STREAK) {
                        ControlEvent ev;
                        Control_Failsafe(&g_ctrl, g_proto, HalTime_NowMs(), &ev);
                        PublishAction(&ev);
                    }
                }
            } else if (!rs485_ok) {
                fail_streak++;
                if (g_hasCtrl && fail_streak == FAILSAFE_FAIL_STREAK) {
                    ControlEvent ev;
                    Control_Failsafe(&g_ctrl, g_proto, HalTime_NowMs(), &ev);
                    PublishAction(&ev);
                }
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
