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

/* 采集数据源策略：Hi3861 默认直连板载多维传感，POSIX 默认 RS485 SIL 仿真。 */
typedef enum {
    SRC_POLICY_RS485 = 1,
    SRC_POLICY_THERMISTOR = 2
} SensorSourcePolicy;

/* 当前设备档案、执行器控制上下文与数据源状态（供下行命令回调共享）。 */
static const DeviceProfile *g_dev = NULL;
static const ProtocolOps *g_proto = NULL;
static ControlCtx g_ctrl;
static int g_hasCtrl = 0;
#ifdef __LITEOS_M__
static SensorSourcePolicy g_srcPolicy = SRC_POLICY_THERMISTOR;
static const char *g_activeSource = "thermistor";
#else
static SensorSourcePolicy g_srcPolicy = SRC_POLICY_RS485;
static const char *g_activeSource = "rs485";
#endif
static int g_serialTelemEnable = APP_SERIAL_TELEM_DEFAULT;

/* 统一事件发送口：按需向 UART0 镜像输出 @TELEM 帧，并走 MQTT 上报。 */
static int PublishMsg(const char *topic, const char *payload)
{
    if (g_serialTelemEnable != 0 && topic != NULL && payload != NULL) {
        printf("@TELEM:%s|%s\r\n", topic, payload);
    }
    return HalNet_MqttPublish(topic, payload);
}

/* 将数据源策略枚举转换为协议字符串。 */
static const char *SourcePolicyStr(SensorSourcePolicy p)
{
    if (p == SRC_POLICY_RS485) {
        return "rs485";
    }
    return "thermistor";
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
    (void)PublishMsg(APP_MQTT_TOPIC_ACTION, payload);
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
        (void)PublishMsg(APP_MQTT_TOPIC_ALARM, payload);
    } else {
        (void)PublishMsg(APP_MQTT_TOPIC_REPORT, payload);
    }
}

/* 上报本地 5 路传感器（热敏/光敏/触摸/声音/雨滴）点位。 */
static void ReportThermistorSample(const HalSensorSample *s,
                                   uint8_t touch_latched,
                                   uint8_t sound_latched)
{
    uint8_t tch = (s->touch_do || touch_latched) ? 1U : 0U;
    uint8_t snd = (s->sound_do == 0U || sound_latched) ? 0U : 1U;

    ReportPointWithSource("温度", s->temp_x10, 10, APP_THERM_ALARM_MAX_X10, "thermistor");
    ReportPointWithSource("therm_adc", s->adc_raw, 1, 0, "thermistor");
    ReportPointWithSource("therm_mv", s->voltage_mv, 1, 0, "thermistor");
    ReportPointWithSource("light_do", s->light_do, 1, 0, "thermistor");
    ReportPointWithSource("rain_do", s->rain_do, 1, 0, "thermistor");
    ReportPointWithSource("sound_do", snd, 1, 0, "thermistor");
    ReportPointWithSource("touch_do", tch, 1, 0, "thermistor");
}

/* 本地传感模式下根据控制模式（auto/prop/readonly）驱动 IO14 PWM5 直流风扇。 */
static void StepLocalFan(uint16_t temp_x10, uint32_t now_ms)
{
    uint8_t cur_pwr;
    uint8_t next_pwr;
    const char *reason = NULL;

    if (!g_hasCtrl) {
        return;
    }
    cur_pwr = HalSensor_GetFanPower();
    next_pwr = cur_pwr;

    if (g_ctrl.mode == CTRL_MODE_READONLY) {
        if (cur_pwr != 0U) {
            next_pwr = 0U;
            reason = "readonly_safe";
        }
    } else if (g_ctrl.mode == CTRL_MODE_AUTO) {
        /* 桌面热敏两位式回差：>=32.0℃ 满转，<=26.0℃ 停转。 */
        if (temp_x10 >= APP_THERM_ALARM_MAX_X10 && cur_pwr == 0U) {
            next_pwr = 100U;
            reason = "local_over_limit";
        } else if (temp_x10 <= 260U && cur_pwr > 0U) {
            next_pwr = 0U;
            reason = "local_recovered";
        }
    } else if (g_ctrl.mode == CTRL_MODE_PROP) {
        /* 桌面热敏比例调速：目标 26.0℃，比例带 10.0℃（36.0℃ 满转），死区 4%。 */
        int32_t diff = (int32_t)temp_x10 - 260;
        uint8_t desired = 0U;
        if (diff > 0) {
            int32_t p = (diff * 100 + 50) / 100;
            desired = (p > 100) ? 100U : (uint8_t)p;
        }
        if ((desired == 0U && cur_pwr > 0U) ||
            (desired > 0U && cur_pwr == 0U) ||
            (unsigned int)(desired > cur_pwr ? (desired - cur_pwr) : (cur_pwr - desired)) >= 4U) {
            next_pwr = desired;
            reason = "local_prop_adjust";
        }
    } else {
        return;
    }

    if (reason != NULL && next_pwr != cur_pwr) {
        ControlEvent ev;
        HalSensor_SetFanPower(next_pwr);
        g_ctrl.power_pct = next_pwr;
        g_ctrl.current_on = (next_pwr > 0U) ? 1U : 0U;
        g_ctrl.state = g_ctrl.current_on ? CTRL_ACTIVE : CTRL_IDLE;
        g_ctrl.last_action_ms = now_ms;
        g_ctrl.has_acted = 1;

        ev.triggered  = 1;
        ev.actuator   = g_ctrl.act->name;
        ev.action     = "power";
        ev.reason     = reason;
        ev.before_val = (int)cur_pwr;
        ev.after_val  = (int)next_pwr;
        ev.power_pct  = (int)next_pwr;
        ev.ok         = 1;
        ev.state      = g_ctrl.state;
        PublishAction(&ev);
    }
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
    if (PublishMsg(APP_MQTT_TOPIC_REPORT, payload) == 0) {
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
    int act_bypass = 0;

    (void)snprintf(payload, sizeof(payload),
                   "{\"device\":\"%s\",\"ip\":\"%s\",\"uptime\":%u,"
                   "\"mode\":\"%s\",\"state\":\"%s\",\"coil\":%d,\"power\":%d,"
                   "\"source_policy\":\"%s\",\"active_source\":\"%s\","
                   "\"actuator_bypassed\":%d}",
                   g_dev->name, HalNet_GetIp(), (unsigned int)uptime_s,
                   mode_s, state_s, coil_on, pwr_pct,
                   SourcePolicyStr(g_srcPolicy), g_activeSource, act_bypass);
    (void)PublishMsg(APP_MQTT_TOPIC_REPORT, payload);
}

/* 手动设置执行器输出功率（0..100%），统一适配板载 PWM5 风扇与 RS485 FC06。 */
static int ApplyManualPower(int pwr, uint32_t now_ms)
{
    ControlEvent ev;

    if (!g_hasCtrl) {
        return -1;
    }
    if (pwr < 0) {
        pwr = 0;
    }
    if (pwr > 100) {
        pwr = 100;
    }
    if (strcmp(g_activeSource, "thermistor") == 0) {
        uint8_t before = HalSensor_GetFanPower();
        Control_SetMode(&g_ctrl, CTRL_MODE_MANUAL);
        HalSensor_SetFanPower((uint8_t)pwr);
        g_ctrl.power_pct = (uint8_t)pwr;
        g_ctrl.current_on = (pwr > 0) ? 1U : 0U;
        g_ctrl.state = g_ctrl.current_on ? CTRL_ACTIVE : CTRL_IDLE;
        ev.triggered = 1;
        ev.actuator = g_ctrl.act->name;
        ev.action = "power";
        ev.reason = "manual_local_power";
        ev.before_val = (int)before;
        ev.after_val = pwr;
        ev.power_pct = pwr;
        ev.ok = 1;
        ev.state = g_ctrl.state;
        PublishAction(&ev);
        ReportHeartbeat(now_ms / 1000U);
        return 0;
    }
    /* RS485 模式下滑条同样直接切入手动模式并驱动 FC06/FC05。 */
    Control_SetMode(&g_ctrl, CTRL_MODE_MANUAL);
    Control_ManualSetPower(&g_ctrl, g_proto, (uint8_t)pwr, now_ms, &ev);
    PublishAction(&ev);
    ReportHeartbeat(now_ms / 1000U);
    return 0;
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
        if (strstr(payload, "\"rs485\"") != NULL) {
            g_srcPolicy = SRC_POLICY_RS485;
            g_activeSource = "rs485";
        } else if (strstr(payload, "\"thermistor\"") != NULL ||
                   strstr(payload, "\"auto\"") != NULL) {
            g_srcPolicy = SRC_POLICY_THERMISTOR;
            g_activeSource = "thermistor";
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
            if (strcmp(g_activeSource, "thermistor") == 0 && HalSensor_GetFanPower() > 0U) {
                uint8_t before = HalSensor_GetFanPower();
                HalSensor_SetFanPower(0U);
                g_ctrl.power_pct = 0U;
                g_ctrl.current_on = 0U;
                g_ctrl.state = CTRL_IDLE;
                ev.triggered = 1; ev.actuator = g_ctrl.act->name; ev.action = "off";
                ev.reason = "readonly_safe"; ev.before_val = (int)before; ev.after_val = 0;
                ev.power_pct = 0; ev.ok = 1; ev.state = g_ctrl.state;
                PublishAction(&ev);
            }
        }
        ReportHeartbeat(now_ms / 1000U);
    } else if (strstr(payload, "reset_lockout") != NULL) {
        Control_ResetLockout(&g_ctrl);
        ReportHeartbeat(now_ms / 1000U);
    } else if (strstr(payload, "\"cmd\":\"actuator\"") != NULL ||
               strstr(payload, "\"cmd\": \"actuator\"") != NULL) {
        uint8_t on = (strstr(payload, ":1") != NULL || strstr(payload, ": 1") != NULL) ? 1U : 0U;
        if (strcmp(g_activeSource, "thermistor") == 0) {
            uint8_t before = HalSensor_GetFanPower();
            uint8_t after = on ? 100U : 0U;
            Control_SetMode(&g_ctrl, CTRL_MODE_MANUAL);
            HalSensor_SetFanPower(after);
            g_ctrl.power_pct = after;
            g_ctrl.current_on = on;
            g_ctrl.state = on ? CTRL_ACTIVE : CTRL_IDLE;
            ev.triggered = 1; ev.actuator = g_ctrl.act->name; ev.action = on ? "on" : "off";
            ev.reason = "manual_local_fan"; ev.before_val = (int)before; ev.after_val = (int)after;
            ev.power_pct = (int)after; ev.ok = 1; ev.state = g_ctrl.state;
            PublishAction(&ev);
            ReportHeartbeat(now_ms / 1000U);
            return;
        }
        Control_ManualSet(&g_ctrl, g_proto, on, now_ms, &ev);
        PublishAction(&ev);
    } else if (strstr(payload, "\"cmd\":\"power\"") != NULL ||
               strstr(payload, "\"cmd\": \"power\"") != NULL) {
        const char *vp = strstr(payload, "\"value\"");
        int pwr = 0;
        if (vp != NULL) {
            vp = strchr(vp, ':');
            if (vp != NULL) {
                while (*vp == ':' || *vp == ' ') { vp++; }
                while (*vp >= '0' && *vp <= '9') { pwr = pwr * 10 + (*vp - '0'); vp++; }
            }
        }
        (void)ApplyManualPower(pwr, now_ms);
    }
}

/* Shell 回调：格式化节点运行状态供 AT+STATUS 输出。 */
static int ShellGetStatus(char *buf, int buf_len)
{
    const char *mode_s = g_hasCtrl ? Control_ModeStr(g_ctrl.mode) : "readonly";
    const char *state_s = g_hasCtrl ? Control_StateStr(g_ctrl.state) : "IDLE";
    int bypass = 0;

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
                   "T=%u.%uC(adc=%u) L=%u(do=%u) TCH=%u SND=%u RAIN=%u",
                   (unsigned int)(s.temp_x10 / 10U),
                   (unsigned int)(s.temp_x10 % 10U),
                   (unsigned int)s.adc_raw,
                   (unsigned int)s.light_adc,
                   (unsigned int)s.light_do,
                   (unsigned int)s.touch_do,
                   (unsigned int)s.sound_do,
                   (unsigned int)s.rain_do);
    return 0;
}

/* Shell 回调：经串口命令切换数据源策略并立即同步心跳。 */
static int ShellSetSource(const char *src_name)
{
    if (src_name == NULL) {
        return -1;
    }
    if (strcmp(src_name, "rs485") == 0) {
        g_srcPolicy = SRC_POLICY_RS485;
        g_activeSource = "rs485";
    } else if (strcmp(src_name, "thermistor") == 0 || strcmp(src_name, "auto") == 0) {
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
        if (strcmp(g_activeSource, "thermistor") == 0 && HalSensor_GetFanPower() > 0U) {
            ControlEvent ev;
            uint8_t before = HalSensor_GetFanPower();
            HalSensor_SetFanPower(0U);
            g_ctrl.power_pct = 0U;
            g_ctrl.current_on = 0U;
            g_ctrl.state = CTRL_IDLE;
            ev.triggered = 1;
            ev.actuator = g_ctrl.act->name;
            ev.action = "off";
            ev.reason = "readonly_safe";
            ev.before_val = (int)before;
            ev.after_val = 0;
            ev.power_pct = 0;
            ev.ok = 1;
            ev.state = g_ctrl.state;
            PublishAction(&ev);
        }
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

/* Shell 回调：经 AT+PWR=<0..100> 手动设置执行器功率。 */
static int ShellSetPower(int pct)
{
    return ApplyManualPower(pct, HalTime_NowMs());
}

/* Shell 回调：经 AT+TELEM=<0|1> 开关 UART0 @TELEM 遥测镜像流。 */
static int ShellSetTelem(int enable)
{
    g_serialTelemEnable = enable ? 1 : 0;
    if (g_serialTelemEnable) {
        ReportBoot();
        ReportHeartbeat(HalTime_NowMs() / 1000U);
    }
    return 0;
}

void AppCore_Run(const AppRuntimeCfg *cfg)
{
    HalNetConfig net_cfg;
    char runtime_broker_ip[64];
    uint16_t runtime_broker_port;
    uint32_t poll_ms;
    uint32_t last_hb_ms;
    uint8_t fail_streak = 0;
    uint8_t touch_latched = 0;
    uint8_t sound_latched = 0;
    uint16_t raw_buf[MAX_POINTS_BATCH];

    g_proto = &g_modbusRtuOps;
    g_dev = DeviceProfile_Get();
    poll_ms = (cfg->poll_ms_override > 0) ? cfg->poll_ms_override : g_dev->poll_ms;

    if (g_dev->actuator_num > 0 && g_dev->actuators != NULL) {
        CtrlMode init_mode = cfg->control_enable ? CTRL_MODE_AUTO : CTRL_MODE_READONLY;
        Control_Init(&g_ctrl, &g_dev->actuators[0], init_mode);
        g_hasCtrl = 1;
    }

    (void)snprintf(runtime_broker_ip, sizeof(runtime_broker_ip), "%s",
                   (cfg->broker_ip != NULL) ? cfg->broker_ip : APP_MQTT_BROKER_IP);
    runtime_broker_port = cfg->broker_port;
    (void)HalNet_LoadNetConfig(runtime_broker_ip, (int)sizeof(runtime_broker_ip),
                               &runtime_broker_port);

    (void)HalSensor_Init();
    {
        HalShellCallbacks shell_cbs;
        shell_cbs.get_status    = ShellGetStatus;
        shell_cbs.read_sensor   = ShellReadSensor;
        shell_cbs.set_source    = ShellSetSource;
        shell_cbs.set_mode      = ShellSetMode;
        shell_cbs.reset_lockout = ShellResetLockout;
        shell_cbs.set_therm_cal = HalSensor_SetThermCal;
        shell_cbs.set_power     = ShellSetPower;
        shell_cbs.set_telem     = ShellSetTelem;
        shell_cbs.get_net_cfg   = HalNet_FormatNetConfig;
        shell_cbs.set_wifi_cfg  = HalNet_SaveWifiConfig;
        shell_cbs.set_mqtt_cfg  = HalNet_SaveMqttConfig;
        shell_cbs.reset_net_cfg = HalNet_ResetNetConfig;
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
        printf("[project] network connect failed, auto-enable UART0 @TELEM fallback\n");
        g_serialTelemEnable = 1;
    }

    net_cfg.broker_ip   = runtime_broker_ip;
    net_cfg.broker_port = runtime_broker_port;
    net_cfg.client_id   = APP_MQTT_CLIENT_ID;
    net_cfg.username    = APP_MQTT_USERNAME;
    net_cfg.password    = APP_MQTT_PASSWORD;
    net_cfg.cmd_topic   = APP_MQTT_TOPIC_CMD;

    if (HalNet_MqttInit(&net_cfg, OnDownlinkCmd) != 0) {
        printf("[project] mqtt init failed (%s:%u)\n",
               runtime_broker_ip, (unsigned int)runtime_broker_port);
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
                ReportThermistorSample(&sample, touch_latched, sound_latched);
                touch_latched = 0;
                sound_latched = 0;
                StepLocalFan(sample.temp_x10, HalTime_NowMs());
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

            if (!rs485_ok) {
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

        /* 串口直连本地传感模式采用高频 500ms 刷新；其余场景沿用档案周期。 */
        {
            uint32_t eff_poll_ms = (g_serialTelemEnable && g_srcPolicy == SRC_POLICY_THERMISTOR)
                                       ? (uint32_t)APP_SERIAL_POLL_MS
                                       : poll_ms;
            while ((HalTime_NowMs() - loop_start) < eff_poll_ms) {
                uint32_t rem = eff_poll_ms - (HalTime_NowMs() - loop_start);
                uint32_t step = (rem > 20U) ? 20U : rem;
                HalSensor_PollLatch(&touch_latched, &sound_latched);
                HalTime_SleepMs(step);
            }
        }
    }
}
