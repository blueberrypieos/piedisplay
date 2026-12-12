/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_GPU_SUSPEND_H
#define GPUD_GPU_SUSPEND_H
#include "gpud_platform_private.h"
void gpud_gpu_suspend_notify(unsigned int kind,unsigned long long sequence,unsigned int flags);
void gpud_gpu_suspend_abandon(void);
int gpud_gpu_suspend_pending(void);
int gpud_gpu_suspend_run(void);
#endif
