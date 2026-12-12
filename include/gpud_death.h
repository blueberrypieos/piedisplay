/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_DEATH_H
#define GPUD_DEATH_H
#define GPUD_DEATH_DEAD_NAME 1U
#define GPUD_DEATH_NO_SENDERS 2U
int gpud_death_start(void);
void gpud_death_stop(void);
int gpud_death_watch(unsigned int port, unsigned int kind, unsigned int loop);
void gpud_death_unwatch(unsigned int port, unsigned int kind, unsigned int loop);
int gpud_death_take(unsigned int loop, unsigned int *port, unsigned int *kind);
#endif
