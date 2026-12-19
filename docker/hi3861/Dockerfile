# Hi3861 OpenHarmony 轻量系统 Linux 编译环境镜像（Ubuntu 20.04 + Python 3.8 + gcc_riscv32）
FROM ubuntu:20.04
ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
    python3 python3-pip python3-setuptools python3-wheel \
    scons build-essential flex bison curl ca-certificates git \
    && ln -sf /usr/bin/python3 /usr/bin/python \
    && rm -rf /var/lib/apt/lists/*

# 安装 SDK 内置 hb 所需的 Python 依赖与签名工具依赖
RUN pip3 install --no-cache-dir \
    prompt_toolkit==1.0.14 kconfiglib PyYAML requests pycryptodome six ecdsa

# 安装 OpenHarmony 官方 Linux 版 RISC-V 32 位交叉编译链
RUN curl -fsSL https://repo.huaweicloud.com/harmonyos/compiler/gcc_riscv32/7.3.0/linux/gcc_riscv32-linux-7.3.0.tar.gz \
    | tar -xz -C /opt

ENV PATH="/opt/gcc_riscv32/bin:/sdk/src/prebuilts/build-tools/linux-x86/bin:${PATH}"
WORKDIR /sdk/src
