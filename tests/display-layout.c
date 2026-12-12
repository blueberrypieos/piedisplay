/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include "pie/gpud_display.h"
_Static_assert(sizeof(struct gpud_display_request)==752,"display request ABI");
_Static_assert(sizeof(struct gpud_display_reply)==112,"display reply ABI");
_Static_assert(sizeof(struct gpud_display_output_reply)==13040,"display output ABI");
_Static_assert(sizeof(struct gpud_display_atomic_plane)==56,"plane state ABI");
_Static_assert(sizeof(struct gpud_display_event)==104,"event ABI");

_Static_assert(sizeof(struct gpud_display_stats_reply)==232,"display statistics ABI");
