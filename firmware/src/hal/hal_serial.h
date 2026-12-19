/*
 * Copyright (c) 2026 HDU IoT Application Project
 * Licensed under the Apache License, Version 2.0 (the "License");
 */

#ifndef HAL_SERIAL_H
#define HAL_SERIAL_H

#include <stdint.h>

/* 串口初始化配置（Hi3861 忽略 port，固定使用 UART1；Linux 必填设备路径）。 */
typedef struct {
    const char *port;
    uint32_t baudrate;
} HalSerialConfig;

/* 初始化底层串口与 RS485 方向控制引脚；返回 0 成功，-1 失败。 */
int HalSerial_Init(const HalSerialConfig *cfg);

/* 写入完整一帧数据（若启用 RS485 半双工 DE，本函数内部保证发完再切回接收）。 */
int HalSerial_Write(const uint8_t *buf, uint16_t len);

/* 在 timeout_ms 毫秒内读取最多 max_len 字节；返回实际读取字节数，出错返回 -1。 */
int HalSerial_ReadTimeout(uint8_t *buf, uint16_t max_len, uint32_t timeout_ms);

/* 清空接收缓冲区中残留的旧字节，避免上一帧干扰本次应答解析。 */
void HalSerial_FlushRx(void);

#endif
