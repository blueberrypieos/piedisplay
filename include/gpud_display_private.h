/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_DISPLAY_PRIVATE_H
#define GPUD_DISPLAY_PRIVATE_H
#include "pie/gpud_driver.h"
#define GPUD_DISPLAY_HUD_ON 1U
#define GPUD_DISPLAY_HUD_QUERY 2U
struct gpud_display_setting {
    uint32_t output_id, enabled, vblank, reserved;
    struct gpud_display_mode mode;
    uint32_t pad;
    uint64_t cookie;
};


#endif
