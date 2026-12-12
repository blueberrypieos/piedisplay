/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_DISPLAY_SCHEDULE_H
#define GPUD_DISPLAY_SCHEDULE_H
#include "gpud_display_backend.h"
int gpud_display_import(unsigned int, const struct gpud_display_buffer_layout *, unsigned int *, unsigned long long *);
int gpud_display_buffer_release(unsigned int);
int gpud_display_atomic(const struct gpud_display_request *);
int gpud_display_schedule_poll(struct gpud_display_update *);
void gpud_display_schedule_revoke(void);
int gpud_display_cancel_waiting(struct gpud_display_update *);
int gpud_display_cancel_pending(struct gpud_display_update *,unsigned int);
void gpud_display_schedule_close(void);
void gpud_display_schedule_epoch(unsigned long long);
int gpud_display_schedule_busy(void);
void gpud_display_statistics(struct gpud_display_stats *);
void gpud_display_hud_stat(int);
void gpud_display_evict(unsigned int);
#endif
