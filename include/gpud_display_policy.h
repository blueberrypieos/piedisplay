/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_DISPLAY_POLICY_H
#define GPUD_DISPLAY_POLICY_H
#include <PIEGfx.h>
static inline int gpud_display_unrecovered_policy(unsigned int soc, unsigned int conditions)
{
    return (soc == kPIEGfxSoCBCM2711 || soc == kPIEGfxSoCBCM2712) && !(conditions & kPIEGfxConditionConsoleRecovery);
}
#endif
