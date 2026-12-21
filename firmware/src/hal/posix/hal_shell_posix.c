/*
 * Copyright (c) 2026 HDU IoT Application Project
 * Licensed under the Apache License, Version 2.0 (the "License");
 */

#include "hal_shell.h"

/* Linux POSIX 节点由 CLI 参数与 MQTT 控制，此处保留轻量空桩。 */
int HalShell_Init(const HalShellCallbacks *cbs)
{
    (void)cbs;
    return 0;
}
