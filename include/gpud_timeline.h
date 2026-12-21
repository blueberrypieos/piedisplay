/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_TIMELINE_H
#define GPUD_TIMELINE_H
#include "gpud_platform_private.h"
#define GPUD_TIMELINE_MAX_POINTS 8U
#define GPUD_TIMELINE_MAX_REFS 1024U
#define GPUD_TIMELINE_DISPLAY_RESERVE 16U
#define GPUD_TIMELINE_GPU_MAX_REFS (GPUD_TIMELINE_MAX_REFS-GPUD_TIMELINE_DISPLAY_RESERVE)
#define GPUD_TIMELINE_RETRY_ROUNDS 10U
#define GPUD_TIMELINE_RESERVE_ATTEMPTS 8U

int gpud_timelines_create(const struct gpud_timeline_point *inputs,unsigned int in_count,
    const struct gpud_timeline_point *outputs,unsigned int out_count,void **result);

int gpud_timelines_check(const struct gpud_timeline_point *,unsigned int,const struct gpud_timeline_point *,unsigned int);


int gpud_timelines_poll(void);
int gpud_timelines_retry(void);
void gpud_timelines_discard(void *acquire,void *release,int error);
void gpud_timelines_cancel_session(unsigned long long session,int error);
#endif
