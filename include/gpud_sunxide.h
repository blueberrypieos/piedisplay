/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_SUNXIDE_H
#define GPUD_SUNXIDE_H
#include <stdint.h>
#include <PIEGfx.h>
#include "gpud_display_backend.h"
#define GPUD_SUNXIDE_OUTPUT 1U
#define GPUD_SUNXIDE_PRIMARY 1U
#define GPUD_SUNXIDE_OVERLAY 2U
#define GPUD_SUNXIDE_HUD 3U
#define GPUD_SUNXIDE_PLANES 3U
#define GPUD_SUNXIDE_DMA_START 0x40000000ULL
#define GPUD_SUNXIDE_DMA_END 0x80000000ULL
struct gpud_sunxide_source {
    uint64_t bus, length;
    uint32_t handle, width, height, pitch, format;
};
struct gpud_sunxide_scene {
    PIEGfxDE33Plane planes[2];
};
int gpud_sunxide_mode(const PIEGfxBootMode *, struct gpud_display_mode *);
int gpud_sunxide_info(const PIEGfxInfoExtended *, PIEGfxTarget *);
int gpud_sunxide_state_valid(const PIEGfxDE33State *, uint64_t generation);
int gpud_sunxide_check(const struct gpud_display_state *, const struct gpud_display_mode *,
    const struct gpud_sunxide_source *, struct gpud_sunxide_scene *);
int gpud_sunxide_hud_plane(const struct gpud_sunxide_source *, const struct gpud_display_mode *, PIEGfxDE33Plane *);
void gpud_sunxide_plan(const struct gpud_sunxide_scene *, const PIEGfxDE33Plane *, uint64_t token,
    uint64_t generation, uint64_t ownership, uint32_t revision, unsigned int hud_only, PIEGfxDE33Plan *);
int gpud_sunxide_planes(unsigned int, struct gpud_display_plane *, unsigned int *);
void gpud_sunxide_output(const struct gpud_display_mode *, struct gpud_display_output *);
uint64_t gpud_sunxide_present_time(const PIEGfxDE33State *, uint64_t frame_time_ns);
int gpud_sunxide_admit(void);
int gpud_sunxide_negotiate(unsigned int);
int gpud_sunxide_start(void);
int gpud_sunxide_stop(void);
void gpud_sunxide_retired(void);
int gpud_sunxide_recovery(void);
extern const struct gpud_display_ops gpud_sunxide_display_ops;
#endif
