/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_SUNXIDE_H
#define GPUD_SUNXIDE_H
#include <stdint.h>
#include <PIEGfx.h>
#include "gpud_display_backend.h"
int gpud_sunxide_admit(void);
int gpud_sunxide_negotiate(unsigned int);
int gpud_sunxide_start(void);
int gpud_sunxide_stop(void);
void gpud_sunxide_retired(void);
int gpud_sunxide_recovery(void);
extern struct gpud_display_ops gpud_sunxide_display_ops;
#endif
