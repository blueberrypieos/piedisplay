/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_BOOTFB_POLICY_H
#define GPUD_BOOTFB_POLICY_H
#include <stdint.h>
#include <string.h>
#include "gpud_display_private.h"
static inline void gpud_bootfb_mode(struct gpud_display_mode *mode, uint32_t width, uint32_t height)
{
    memset(mode, 0, sizeof(*mode));
    mode->hdisplay = (uint16_t)width;
    mode->vdisplay = (uint16_t)height;
    memcpy(mode->name, "boot", 5);
}
static inline int gpud_bootfb_setting(const struct gpud_display_setting *settings,
    const unsigned int *ports, unsigned int count, const struct gpud_display_mode *mode)
{
    return count == 1 && settings[0].output_id == 1 && settings[0].enabled == 1 &&
        !settings[0].vblank && !settings[0].reserved && !settings[0].pad && !settings[0].cookie &&
        ports[0] && !memcmp(&settings[0].mode, mode, sizeof(*mode));
}
#endif
