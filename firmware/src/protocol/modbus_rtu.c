/*
 * Copyright (c) 2026 HDU IoT Application Project
 * Licensed under the Apache License, Version 2.0 (the "License");
 */

/* 平台无关 Modbus RTU 主站实现：支持 FC03 批量读、FC01 读线圈、FC05 写线圈、FC06 写寄存器。 */

#include "modbus_rtu.h"
#include "hal_serial.h"

#include <string.h>

#define MODBUS_FC_READ_COILS    0x01
#define MODBUS_FC_READ_HOLDING  0x03
#define MODBUS_FC_WRITE_COIL    0x05
#define MODBUS_FC_WRITE_REG     0x06
#define MODBUS_FC_EXCEPTION     0x80

#define MODBUS_REQ_LEN          8
#define MODBUS_RSP_MAX_LEN      256
#define MODBUS_TIMEOUT_MS       500
#define MODBUS_RETRY_COUNT      1

/* 计算 Modbus CRC16（多项式 0xA001，低字节在前）。 */
static uint16_t Crc16_Modbus(const uint8_t *data, uint16_t len)
{
    uint16_t crc = 0xFFFF;
    uint16_t i;
    uint8_t j;

    for (i = 0; i < len; i++) {
        crc ^= data[i];
        for (j = 0; j < 8; j++) {
            if (crc & 0x0001U) {
                crc = (uint16_t)((crc >> 1) ^ 0xA001U);
            } else {
                crc >>= 1;
            }
        }
    }
    return crc;
}

/* 接收定长应答帧，兼容分片到达场景；返回已收字节数。 */
static int RecvExactFrame(uint8_t *buf, uint16_t expect_len)
{
    uint16_t total = 0;
    uint32_t timeout = MODBUS_TIMEOUT_MS;

    while (total < expect_len) {
        int n = HalSerial_ReadTimeout(buf + total, (uint16_t)(expect_len - total), timeout);
        if (n <= 0) {
            break;
        }
        total += (uint16_t)n;
        /* 首字节到达后缩短帧内字节间隔超时。 */
        timeout = 80;
    }
    return (int)total;
}

/* 发送 8 字节请求并校验应答 CRC 与站号/功能码；返回 0 成功。 */
static int Transact(const uint8_t req[MODBUS_REQ_LEN], uint8_t *rsp, uint16_t expect_len)
{
    int attempt;

    for (attempt = 0; attempt <= MODBUS_RETRY_COUNT; attempt++) {
        int got;
        uint16_t calc_crc;
        uint16_t recv_crc;

        HalSerial_FlushRx();
        if (HalSerial_Write(req, MODBUS_REQ_LEN) < 0) {
            continue;
        }
        got = RecvExactFrame(rsp, expect_len);
        if (got != (int)expect_len) {
            continue;
        }
        if (rsp[0] != req[0] || (rsp[1] & MODBUS_FC_EXCEPTION) != 0 || rsp[1] != req[1]) {
            continue;
        }
        calc_crc = Crc16_Modbus(rsp, (uint16_t)(expect_len - 2U));
        recv_crc = (uint16_t)(rsp[expect_len - 2U] | ((uint16_t)rsp[expect_len - 1U] << 8));
        if (calc_crc == recv_crc) {
            return 0;
        }
    }
    return -1;
}

/* 组装标准 8 字节 Modbus RTU 请求帧（含 CRC16）。 */
static void BuildReq8(uint8_t req[MODBUS_REQ_LEN], uint8_t slave, uint8_t fc,
                      uint16_t addr, uint16_t arg)
{
    uint16_t crc;
    req[0] = slave;
    req[1] = fc;
    req[2] = (uint8_t)((addr >> 8) & 0xFFU);
    req[3] = (uint8_t)(addr & 0xFFU);
    req[4] = (uint8_t)((arg >> 8) & 0xFFU);
    req[5] = (uint8_t)(arg & 0xFFU);
    crc = Crc16_Modbus(req, 6);
    req[6] = (uint8_t)(crc & 0xFFU);
    req[7] = (uint8_t)((crc >> 8) & 0xFFU);
}

static int ModbusRtu_Init(const char *port, uint32_t baudrate)
{
    HalSerialConfig cfg;
    cfg.port = port;
    cfg.baudrate = baudrate;
    return HalSerial_Init(&cfg);
}

static int ModbusRtu_ReadRegs(uint8_t slave, uint16_t addr, uint16_t *buf, uint16_t len)
{
    uint8_t req[MODBUS_REQ_LEN];
    uint8_t rsp[MODBUS_RSP_MAX_LEN];
    uint16_t expect_len;
    uint16_t i;

    if (buf == NULL || len == 0 || len > 120) {
        return -1;
    }
    expect_len = (uint16_t)(5U + len * 2U);
    BuildReq8(req, slave, MODBUS_FC_READ_HOLDING, addr, len);
    if (Transact(req, rsp, expect_len) != 0 || rsp[2] != (uint8_t)(len * 2U)) {
        return -1;
    }
    for (i = 0; i < len; i++) {
        buf[i] = (uint16_t)(((uint16_t)rsp[3U + i * 2U] << 8) | rsp[4U + i * 2U]);
    }
    return 0;
}

static int ModbusRtu_ReadCoil(uint8_t slave, uint16_t addr, uint8_t *on)
{
    uint8_t req[MODBUS_REQ_LEN];
    uint8_t rsp[8];

    if (on == NULL) {
        return -1;
    }
    BuildReq8(req, slave, MODBUS_FC_READ_COILS, addr, 1);
    if (Transact(req, rsp, 6) != 0 || rsp[2] != 1) {
        return -1;
    }
    *on = (uint8_t)(rsp[3] & 0x01U);
    return 0;
}

static int ModbusRtu_WriteCoil(uint8_t slave, uint16_t addr, uint8_t on)
{
    uint8_t req[MODBUS_REQ_LEN];
    uint8_t rsp[MODBUS_REQ_LEN];
    uint16_t val = on ? 0xFF00U : 0x0000U;

    BuildReq8(req, slave, MODBUS_FC_WRITE_COIL, addr, val);
    if (Transact(req, rsp, MODBUS_REQ_LEN) != 0) {
        return -1;
    }
    /* FC05 标准应答为请求的精确回显。 */
    return (memcmp(req, rsp, 6) == 0) ? 0 : -1;
}

static int ModbusRtu_WriteReg(uint8_t slave, uint16_t addr, uint16_t val)
{
    uint8_t req[MODBUS_REQ_LEN];
    uint8_t rsp[MODBUS_REQ_LEN];

    BuildReq8(req, slave, MODBUS_FC_WRITE_REG, addr, val);
    if (Transact(req, rsp, MODBUS_REQ_LEN) != 0) {
        return -1;
    }
    return (memcmp(req, rsp, 6) == 0) ? 0 : -1;
}

const ProtocolOps g_modbusRtuOps = {
    .name       = "modbus-rtu",
    .init       = ModbusRtu_Init,
    .read_regs  = ModbusRtu_ReadRegs,
    .read_coil  = ModbusRtu_ReadCoil,
    .write_coil = ModbusRtu_WriteCoil,
    .write_reg  = ModbusRtu_WriteReg,
};
