#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""受管 Modbus RTU 从站服务封装，支持线程安全读写保持寄存器与线圈。"""

import asyncio
import threading
import time

from pymodbus import FramerType
from pymodbus.datastore import ModbusSequentialDataBlock
from pymodbus.server import ModbusSerialServer


class TrackedCoilDataBlock(ModbusSequentialDataBlock):
    """支持写事件记录与「继电器粘连」故障注入的线圈数据块。

    Attributes:
        writes: 历史写操作列表，每项为 (时间戳, 起始地址, 写入布尔值列表)。
        stuck_enabled: 为 True 时忽略外部写改变，始终返回 stuck_value。
        stuck_value: 粘连时的固定回读状态。
    """

    def __init__(self, address, values):
        super().__init__(address, values)
        self.writes = []
        self.stuck_enabled = False
        self.stuck_value = False
        self._lock = threading.Lock()

    def set_stuck(self, enabled, value=False):
        """设置或解除继电器粘连故障。"""
        with self._lock:
            self.stuck_enabled = bool(enabled)
            self.stuck_value = bool(value)
            if self.stuck_enabled:
                super().setValues(self.address, [self.stuck_value] * len(self.values))

    def setValues(self, address, values):
        """拦截线圈写入并记录审计事件；粘连模式下保持回读值不变。"""
        with self._lock:
            vals = [bool(v) for v in (values if isinstance(values, list) else [values])]
            self.writes.append((time.time(), address, vals))
            if self.stuck_enabled:
                return
            super().setValues(address, vals)

    def getValues(self, address, count=1):
        """读取线圈状态；粘连模式下固定返回故障态。"""
        with self._lock:
            if self.stuck_enabled:
                return [self.stuck_value] * count
            return super().getValues(address, count)


class ManagedModbusServer:
    """在独立后台事件循环线程中运行单个 Modbus RTU 串口从站。"""

    def __init__(self, context, unit_id, serial_config, coil_block=None):
        self.context = context
        self.unit_id = unit_id
        self.coil_block = coil_block
        self.serial_config = {
            "port": serial_config["port"],
            "baudrate": serial_config["baudrate"],
            "bytesize": 8,
            "parity": serial_config.get("parity", "N"),
            "stopbits": serial_config.get("stopbits", 1),
        }
        self.loop = None
        self.server = None
        self.thread = None
        self.ready = threading.Event()
        self.error = None

    def start(self):
        """启动后台服务线程并等待串口绑定完成。"""
        if self.thread is not None:
            raise RuntimeError("Modbus server has already been started")
        self.loop = asyncio.new_event_loop()
        self.thread = threading.Thread(target=self._run, name="modbus-rtu-server", daemon=True)
        self.thread.start()
        if not self.ready.wait(5):
            self.stop()
            raise TimeoutError("Modbus 从站启动超过 5 秒")
        if self.error is not None:
            raise RuntimeError("Modbus 从站启动失败：{}".format(self.error))

    def _run(self):
        asyncio.set_event_loop(self.loop)
        try:
            self.loop.run_until_complete(self._serve())
        except Exception as error:
            self.error = error
            self.ready.set()
        finally:
            if not self.loop.is_closed():
                self.loop.close()

    async def _serve(self):
        self.server = ModbusSerialServer(
            self.context,
            framer=FramerType.RTU,
            **self.serial_config,
        )
        await self.server.serve_forever(background=True)
        self.ready.set()
        await self.server.serving

    def _call_on_loop(self, operation, timeout=2):
        """在从站事件循环线程中安全执行一次 datastore 操作。"""
        if self.loop is None or self.thread is None or not self.thread.is_alive():
            raise RuntimeError("Modbus server is not running")
        completed = threading.Event()
        result = []

        def invoke():
            try:
                result.append(operation(self.context[self.unit_id]))
            except Exception as error:
                result.append(error)
            finally:
                completed.set()

        self.loop.call_soon_threadsafe(invoke)
        if not completed.wait(timeout):
            raise TimeoutError("Modbus 寄存器操作超时")
        if isinstance(result[0], Exception):
            raise RuntimeError("Modbus 寄存器操作失败：{}".format(result[0]))
        return result[0]

    def get_registers(self, address, count):
        """读取保持寄存器（FC03）当前值。"""
        return self._call_on_loop(lambda slave: slave.getValues(3, address, count=count))

    def set_registers(self, address, values):
        """在线更新保持寄存器值。"""
        self._call_on_loop(lambda slave: slave.setValues(3, address, values))

    def get_coils(self, address, count=1):
        """读取线圈（FC01）当前状态列表。"""
        return [bool(v) for v in self._call_on_loop(lambda slave: slave.getValues(1, address, count=count))]

    def set_coils(self, address, values):
        """在线更新线圈状态。"""
        self._call_on_loop(lambda slave: slave.setValues(1, address, values))

    def set_coil_stuck(self, enabled, value=False):
        """注入或解除线圈粘连故障。"""
        if self.coil_block is not None:
            self.coil_block.set_stuck(enabled, value)

    def get_coil_writes(self):
        """返回历史线圈写事件副本。"""
        if self.coil_block is None:
            return []
        return list(self.coil_block.writes)

    def stop(self):
        """停止从站并释放串口资源，可安全重复调用。"""
        if self.loop is None or self.thread is None or not self.thread.is_alive():
            return
        if self.server is not None:
            future = asyncio.run_coroutine_threadsafe(self.server.shutdown(), self.loop)
            try:
                future.result(timeout=3)
            except Exception:
                self.loop.call_soon_threadsafe(self.loop.stop)
        self.thread.join(timeout=3)
        if self.thread.is_alive():
            self.loop.call_soon_threadsafe(self.loop.stop)
            self.thread.join(timeout=2)
