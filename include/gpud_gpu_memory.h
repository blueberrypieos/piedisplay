/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_GPU_MEMORY_H
#define GPUD_GPU_MEMORY_H
#include "pie/gpud_platform.h"
int gpud_gpu_set_dma_mask(unsigned long long mask);
void gpud_gpu_power_begin(unsigned int operation);
int gpud_gpu_power_end(unsigned int operation, int status);
#endif
