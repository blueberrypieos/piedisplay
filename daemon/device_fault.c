/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include "gpud_platform_private.h"
#include "gpud_gpu_backend.h"
#include "gpud_loop.h"
static int errors[GPUD_DEVICE_COUNT];
int gpud_device_error(unsigned int role)
{
    return role<GPUD_DEVICE_COUNT?__atomic_load_n(&errors[role],__ATOMIC_ACQUIRE):-5;
}
int gpud_device_fail(unsigned int role)
{
    if (role>=GPUD_DEVICE_COUNT) return -5;
    int empty=0;
    if (__atomic_compare_exchange_n(&errors[role],&empty,-5,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
        if (role==GPUD_DEVICE_GPU) gpud_gpu_state_set(GPUD_GPU_FAILED,-5);
        gpud_loop_wake(role==GPUD_DEVICE_GPU?GPUD_LOOP_GPU:GPUD_LOOP_DISPLAY,
            role==GPUD_DEVICE_GPU?GPUD_WAKE_GPU:GPUD_WAKE_DISPLAY);
    }
    return -5;
}
