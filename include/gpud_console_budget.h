/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_CONSOLE_BUDGET_H
#define GPUD_CONSOLE_BUDGET_H
static inline int gpud_console_memory_short(int error)
{
    return error == -28 || error == -12;
}
#endif
