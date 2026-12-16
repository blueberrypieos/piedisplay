/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_RKVOP_H
#define GPUD_RKVOP_H
#include "gpud_display_backend.h"
enum { RKVOP_IRQ_IGNORED = 1U, RKVOP_IRQ_WAKE = 2U, RKVOP_IRQ_PRESENTED = 4U };
int gpud_rkvop_start(void);
int gpud_rkvop_stop(void);
void gpud_rkvop_retired(void);
unsigned long long gpud_rkvop_capabilities(void);
int gpud_rkvop_outputs(unsigned int, struct gpud_display_output *, unsigned int *, unsigned long long *);
int gpud_rkvop_planes(unsigned int, struct gpud_display_plane *, unsigned int *);
int gpud_rkvop_hud(unsigned int, unsigned int);
int gpud_rkvop_poll(struct gpud_display_update *);
int gpud_rkvop_defer_close(void);
int gpud_rkvop_close(void);
#endif
