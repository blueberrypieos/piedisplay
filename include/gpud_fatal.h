/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_FATAL_H
#define GPUD_FATAL_H

#define GPUD_FATAL_IMAGES 16U
#define GPUD_FATAL_PATH_SIZE 256U
int gpud_fatal_install(void);
void gpud_fatal_image(unsigned int slot, const char *path, const void *base);
#endif
