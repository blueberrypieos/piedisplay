/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_LOCK_H
#define GPUD_LOCK_H
#define GPUD_LOCK_WAIT_MS 30000U
#define GPUD_LOCK_POLL_MS 100U
int gpud_lock_take(const char *path, unsigned int wait_ms);
#endif
