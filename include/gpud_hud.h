/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_HUD_H
#define GPUD_HUD_H
#include <stdint.h>
#include "gpud_platform_private.h"
#define GPUD_HUD_WIDTH 96U
#define GPUD_HUD_HEIGHT 20U
#define GPUD_HUD_SAMPLES 2048U
#define GPUD_HUD_PERIOD_NS 500000000ULL
struct gpud_hud_meter {
    uint64_t times[GPUD_HUD_SAMPLES];
    unsigned int first, count, direct;
};
void gpud_hud_record(struct gpud_hud_meter *, uint64_t, unsigned int);
void gpud_hud_text(struct gpud_hud_meter *, uint64_t, char *, unsigned int);
int gpud_hud_draw(uint32_t *, unsigned int, unsigned int, unsigned int, const char *);
int gpud_hud_control(unsigned int, unsigned int *, unsigned int *);
void gpud_hud_completed(unsigned int, uint64_t, unsigned int);
void gpud_hud_tick(void);
int gpud_hud_busy(void);
int gpud_hud_pending(void);
unsigned long long gpud_hud_next_tick(unsigned long long);
int gpud_hud_shown(unsigned int);
unsigned int gpud_hud_vblank_wait(unsigned int);
int gpud_hud_prepare(unsigned int,unsigned int,unsigned int,unsigned int *,unsigned int *,unsigned int *);
int gpud_hud_buffer(unsigned int,unsigned int,unsigned int *,unsigned int *,unsigned int *);
void gpud_hud_event(unsigned int,uint64_t,uint64_t,unsigned int);
void gpud_hud_hidden(void);
void gpud_hud_fini(void);
#endif
