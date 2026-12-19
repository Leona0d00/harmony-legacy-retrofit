/*
 * Copyright (c) 2026 HDU IoT Application Project
 * Licensed under the Apache License, Version 2.0 (the "License");
 */

#define _DEFAULT_SOURCE
#include "hal_serial.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/select.h>
#include <termios.h>
#include <unistd.h>

/* Linux/WSL 串口文件描述符；-1 表示尚未打开。 */
static int g_fd = -1;

/* 将整型波特率转换为 POSIX termios 常量；未知波特率回退 9600。 */
static speed_t BaudToSpeed(uint32_t baud)
{
    switch (baud) {
        case 4800:   return B4800;
        case 9600:   return B9600;
        case 19200:  return B19200;
        case 38400:  return B38400;
        case 57600:  return B57600;
        case 115200: return B115200;
        default:     return B9600;
    }
}

int HalSerial_Init(const HalSerialConfig *cfg)
{
    struct termios tty;
    speed_t spd;

    if (cfg == NULL || cfg->port == NULL || cfg->port[0] == '\0') {
        return -1;
    }
    if (g_fd >= 0) {
        close(g_fd);
        g_fd = -1;
    }

    g_fd = open(cfg->port, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (g_fd < 0) {
        perror("[hal_serial_posix] open");
        return -1;
    }

    memset(&tty, 0, sizeof(tty));
    if (tcgetattr(g_fd, &tty) == 0) {
        cfmakeraw(&tty);
        spd = BaudToSpeed(cfg->baudrate);
        cfsetispeed(&tty, spd);
        cfsetospeed(&tty, spd);
        tty.c_cflag |= (CLOCAL | CREAD);
        tty.c_cflag &= ~(PARENB | CSTOPB);
        tty.c_cflag &= ~CSIZE;
        tty.c_cflag |= CS8;
        (void)tcsetattr(g_fd, TCSANOW, &tty);
    }

    HalSerial_FlushRx();
    return 0;
}

int HalSerial_Write(const uint8_t *buf, uint16_t len)
{
    uint16_t sent = 0;

    if (g_fd < 0) {
        return -1;
    }
    while (sent < len) {
        ssize_t n = write(g_fd, buf + sent, len - sent);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) {
                usleep(1000);
                continue;
            }
            return -1;
        }
        sent += (uint16_t)n;
    }
    (void)tcdrain(g_fd);
    return (int)sent;
}

int HalSerial_ReadTimeout(uint8_t *buf, uint16_t max_len, uint32_t timeout_ms)
{
    fd_set rfds;
    struct timeval tv;
    int ready;
    ssize_t n;

    if (g_fd < 0 || max_len == 0) {
        return -1;
    }
    FD_ZERO(&rfds);
    FD_SET(g_fd, &rfds);
    tv.tv_sec = (time_t)(timeout_ms / 1000U);
    tv.tv_usec = (suseconds_t)((timeout_ms % 1000U) * 1000U);

    ready = select(g_fd + 1, &rfds, NULL, NULL, &tv);
    if (ready <= 0) {
        return 0;
    }
    n = read(g_fd, buf, max_len);
    return (n < 0) ? 0 : (int)n;
}

void HalSerial_FlushRx(void)
{
    if (g_fd >= 0) {
        (void)tcflush(g_fd, TCIFLUSH);
    }
}
