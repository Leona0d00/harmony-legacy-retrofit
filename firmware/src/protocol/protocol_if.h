/*
 * Copyright (c) 2026 HDU IoT Application Project
 * Licensed under the Apache License, Version 2.0 (the "License");
 */

#ifndef PROTOCOL_IF_H
#define PROTOCOL_IF_H

#include <stdint.h>

/* 协议层统一接口（HDF 同构驱动语义）：业务与控制层仅依赖本结构。 */
typedef struct {
    const char *name;
    int (*init)(const char *port, uint32_t baudrate);
    int (*read_regs)(uint8_t slave, uint16_t addr, uint16_t *buf, uint16_t len);
    int (*read_coil)(uint8_t slave, uint16_t addr, uint8_t *on);
    int (*write_coil)(uint8_t slave, uint16_t addr, uint8_t on);
    int (*write_reg)(uint8_t slave, uint16_t addr, uint16_t val);
} ProtocolOps;

#endif
