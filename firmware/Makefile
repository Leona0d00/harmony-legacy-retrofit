# Linux / WSL 原生固件构建（选项 C：POSIX 后端，零第三方 C 库依赖）
CC      ?= gcc
CFLAGS  ?= -std=c99 -Wall -Wextra -O2 \
           -Iinclude -Isrc -Isrc/hal -Isrc/device -Isrc/logic -Isrc/protocol
OUT_DIR := build-linux
TARGET  := $(OUT_DIR)/retrofit_node

SRCS := src/app_core.c \
        src/main_posix.c \
        src/device/device_profile.c \
        src/device/profiles/profile_demo.c \
        src/device/profiles/profile_template.c \
        src/logic/alarm.c \
        src/logic/control.c \
        src/protocol/modbus_rtu.c \
        src/hal/posix/hal_serial_posix.c \
        src/hal/posix/hal_time_posix.c \
        src/hal/posix/hal_net_posix.c \
        src/hal/posix/hal_sensor_posix.c \
        src/hal/posix/hal_shell_posix.c

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(SRCS)
	@mkdir -p $(OUT_DIR)
	$(CC) $(CFLAGS) -o $@ $(SRCS)

clean:
	rm -rf $(OUT_DIR)
