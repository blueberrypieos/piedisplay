/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_GPU_ACCOUNT_H
#define GPUD_GPU_ACCOUNT_H
#include "gpud_platform_private.h"
#include "pie/gpud_gpu.h"
struct gpud_gpu_account *gpud_gpu_account_create(unsigned int);
int gpud_gpu_account_init(unsigned long long,unsigned long long,unsigned long long,unsigned int,const char *);
void gpud_gpu_account_ceiling(unsigned long long total);
void gpud_gpu_account_surfaces(unsigned long long program,unsigned long long buffer);
unsigned long long gpud_gpu_account_planned(const unsigned long long *saved);
void gpud_gpu_account_configure(const unsigned long long *saved);
unsigned int gpud_gpu_account_check(unsigned int item,unsigned long long bytes,unsigned long long *limit);
void gpud_gpu_account_memory(struct gpud_gpu_memory_state *memory);
void gpud_gpu_budget_values(struct gpud_gpu_account *,unsigned long long *,unsigned long long *);
void gpud_gpu_account_budget(unsigned long long *,unsigned long long *,unsigned long long *,unsigned long long *);
int gpud_gpu_device_charge(unsigned long long);
void gpud_gpu_device_uncharge(unsigned long long);
void gpud_gpu_account_report(void);
void gpud_gpu_class_limits(const struct gpud_gpu_account *,unsigned int,struct gpud_gpu_memory_limits *);
#endif
