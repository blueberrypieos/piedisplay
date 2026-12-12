/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_BOOTFB_H
#define GPUD_BOOTFB_H
#include "gpud_display_backend.h"
int gpud_bootfb_start(void);
int gpud_bootfb_events_start(void);
int gpud_bootfb_native_begin(void);
int gpud_bootfb_native_end(void);
int gpud_bootfb_available(void);
unsigned long long gpud_bootfb_capabilities(void);
int gpud_bootfb_stop(void);
int gpud_bootfb_graphics(int);
int gpud_bootfb_outputs(unsigned int, struct gpud_display_output *, unsigned int *, unsigned long long *);
int gpud_bootfb_modeset(const struct gpud_display_setting *, const unsigned int *, unsigned int);
int gpud_bootfb_flip(const struct gpud_display_setting *, unsigned int, void *);
int gpud_bootfb_poll(struct gpud_display_update *);
int gpud_bootfb_close(void);
#endif
