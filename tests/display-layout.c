/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include <stddef.h>
#include "pie/gpud_display.h"
_Static_assert(GPUD_DISPLAY_AUTHORIZE==14,"display authorization opcode");
_Static_assert(offsetof(struct gpud_display_request,data.authorize.pid)==192,"display authorization PID");
_Static_assert(sizeof(struct gpud_display_request)==752,"display request ABI");
_Static_assert(sizeof(struct gpud_display_reply)==112,"display reply ABI");
_Static_assert(sizeof(struct gpud_display_output_reply)==13040,"display output ABI");
_Static_assert(sizeof(struct gpud_display_atomic_plane)==56,"plane state ABI");
_Static_assert(sizeof(struct gpud_display_event)==104,"event ABI");

_Static_assert(sizeof(struct gpud_display_stats_reply)==232,"display statistics ABI");
_Static_assert(GPUD_DISPLAY_MODE_GET==15 && GPUD_DISPLAY_MODE_SET==16,"display mode setting opcodes");
_Static_assert(offsetof(struct gpud_display_request,data.mode)==192,"display mode request offset");
_Static_assert(sizeof(struct gpud_display_mode_request)==56,"display mode request ABI");
_Static_assert(sizeof(struct gpud_display_setting_reply)==13064,"display mode setting reply ABI");
_Static_assert(sizeof(struct gpud_display_buffer_layout)==72,"buffer layout ABI");
_Static_assert(offsetof(struct gpud_display_buffer_layout,modifier)==16,"buffer layout modifier");
_Static_assert(offsetof(struct gpud_display_buffer_layout,offsets)==24,"buffer layout offsets");
_Static_assert(offsetof(struct gpud_display_buffer_layout,pitches)==56,"buffer layout pitches");
_Static_assert(GPUD_DISPLAY_CAP_LAYOUTS==1024,"layouts capability");
_Static_assert(GPUD_DISPLAY_STATE_MATRIX_MASK==7U<<GPUD_DISPLAY_STATE_MATRIX_SHIFT &&
    GPUD_DISPLAY_STATE_MATRIX_BT601==1U<<GPUD_DISPLAY_STATE_MATRIX_SHIFT &&
    GPUD_DISPLAY_STATE_MATRIX_BT709==2U<<GPUD_DISPLAY_STATE_MATRIX_SHIFT &&
    GPUD_DISPLAY_STATE_MATRIX_BT2020==3U<<GPUD_DISPLAY_STATE_MATRIX_SHIFT &&
    GPUD_DISPLAY_STATE_RANGE_FULL==0x80U,"plane colour bits");
