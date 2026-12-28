/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_RKVOP_REGS_H
#define GPUD_RKVOP_REGS_H
#include <PIEVOP2.h>
#include <PIEGfx.h>
#include "gpud_display_backend.h"
struct pie_vop2_io {
    void *context;
    uint32_t (*read)(void *,uint32_t);
    void (*write)(void *,uint32_t,uint32_t);
};
#define GPUD_RKVOP_PRIMARY 1U
#define GPUD_RKVOP_HUD 2U
#define GPUD_RKVOP_WRITES 64U
struct gpud_rkvop_image {
    struct gpud_display_plane_state state;
    struct gpud_surface surface;
    unsigned int enabled;
};
struct gpud_rkvop_plan {
    unsigned int count;
    struct { uint32_t offset, value; } writes[GPUD_RKVOP_WRITES];
};
int gpud_rkvop_mode(const PIEGfxBootMode *, struct gpud_display_mode *);
int gpud_rkvop_plan(struct pie_vop2_io *, const struct gpud_display_mode *,
    const struct gpud_rkvop_image *, struct gpud_rkvop_plan *);
void gpud_rkvop_apply(struct pie_vop2_io *, const struct gpud_rkvop_plan *);
int gpud_rkvop_latched(struct pie_vop2_io *, const struct gpud_rkvop_plan *);
#endif
