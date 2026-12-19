/*
 * Copyright (c) 2026 HDU IoT Application Project
 * Licensed under the Apache License, Version 2.0 (the "License");
 */

#include "hal_serial.h"
#include "app_config.h"

#include "hi_gpio.h"
#include "hi_io.h"
#include "hi_time.h"
#include "hi_uart.h"

#define UART1_TX_PIN            HI_IO_NAME_GPIO_0
#define UART1_TX_GPIO_FUN       HI_IO_FUNC_GPIO_0_UART1_TXD
#define UART1_RX_PIN            HI_IO_NAME_GPIO_1
#define UART1_RX_GPIO_FUN       HI_IO_FUNC_GPIO_1_UART1_RXD

/* 记录当前波特率，用于按帧长估算 RS485 发送末字节移出时间。 */
static uint32_t g_baudrate = APP_RS485_BAUDRATE;

int HalSerial_Init(const HalSerialConfig *cfg)
{
    hi_uart_attribute attr = {0};

    if (cfg != NULL && cfg->baudrate > 0) {
        g_baudrate = cfg->baudrate;
    }

    hi_gpio_init();

    hi_io_set_pull(UART1_TX_PIN, HI_IO_PULL_UP);
    hi_io_set_func(UART1_TX_PIN, UART1_TX_GPIO_FUN);
    hi_gpio_set_dir(UART1_TX_PIN, HI_GPIO_DIR_OUT);

    hi_io_set_pull(UART1_RX_PIN, HI_IO_PULL_NONE);
    hi_io_set_func(UART1_RX_PIN, UART1_RX_GPIO_FUN);
    hi_gpio_set_dir(UART1_RX_PIN, HI_GPIO_DIR_IN);

#ifdef APP_RS485_DE_PIN
    hi_io_set_func(APP_RS485_DE_PIN, APP_RS485_DE_GPIO_FUN);
    hi_gpio_set_dir(APP_RS485_DE_PIN, HI_GPIO_DIR_OUT);
    hi_gpio_set_ouput_val(APP_RS485_DE_PIN, HI_GPIO_VALUE0);
#endif

    attr.baud_rate = g_baudrate;
    attr.data_bits = HI_UART_DATA_BIT_8;
    attr.stop_bits = HI_UART_STOP_BIT_1;
    attr.parity = HI_UART_PARITY_NONE;

    return (hi_uart_init(HI_UART_IDX_1, &attr, NULL) == 0) ? 0 : -1;
}

int HalSerial_Write(const uint8_t *buf, uint16_t len)
{
    int ret;
#ifdef APP_RS485_DE_PIN
    uint32_t wait_us;
    hi_gpio_set_ouput_val(APP_RS485_DE_PIN, HI_GPIO_VALUE1);
#endif

    ret = hi_uart_write(HI_UART_IDX_1, buf, len);

#ifdef APP_RS485_DE_PIN
    /* 按每字节 10bit 加 2ms 余量等待硬件 FIFO 移出完成，避免截断帧尾。 */
    wait_us = ((uint32_t)len * 10000000U + g_baudrate - 1U) / g_baudrate + 2000U;
    hi_udelay(wait_us);
    hi_gpio_set_ouput_val(APP_RS485_DE_PIN, HI_GPIO_VALUE0);
#endif
    return ret;
}

int HalSerial_ReadTimeout(uint8_t *buf, uint16_t max_len, uint32_t timeout_ms)
{
    return hi_uart_read_timeout(HI_UART_IDX_1, buf, max_len, timeout_ms);
}

void HalSerial_FlushRx(void)
{
    uint8_t drain[32];
    while (hi_uart_read_timeout(HI_UART_IDX_1, drain, sizeof(drain), 5) > 0) {
    }
}
