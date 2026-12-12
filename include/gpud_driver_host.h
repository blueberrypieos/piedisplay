/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_DRIVER_HOST_H
#define GPUD_DRIVER_HOST_H
#include "pie/gpud_driver.h"
#define GPUD_DRIVER_MAX 16U
#define GPUD_DRIVER_MAX_DISPLAYS 4U
#define GPUD_GPU_TARGET_NONE 0xffffffffU
#define GPUD_DRIVER_START_LIMIT 3U
const char *gpud_driver_check(const struct gpud_driver *driver);
unsigned int gpud_drivers_open(const char *directory);
void gpud_drivers_none(void);
void gpud_drivers_probe(void);
int gpud_drivers_command(const char *name);
int gpud_drivers_list(const char *directory);
int gpud_driver_command_check(int argc, char **argv);
int gpud_driver_command(int argc, char **argv);
int gpud_driver_starts_check(const char *marker);
void gpud_driver_starts_begin(void);
void gpud_driver_starts_release(void);
void gpud_driver_starts_finish(int clean);
int gpud_driver_starts_settle(unsigned long long began_ns, unsigned long long now_ns, int gpu_initialized);
void gpud_driver_command_setup(void);
unsigned int gpud_drivers_present(const char *directory);
const struct gpud_driver *gpud_display_driver(void);
const void *gpud_display_owner(void);
const void *gpud_driver_group(const void *owner);
void gpud_display_report(const char *builtin);
int gpud_driver_loaded(void);
int gpud_driver_console(void);
int gpud_driver_error(int error);
void gpud_driver_reset(void);
void gpud_driver_thread_exit(void);
int gpud_gpu_available(void);
const struct gpud_driver_gpu_info *gpud_gpu_info(void);
int gpud_gpu_target_set(unsigned int target);
unsigned int gpud_gpu_active_target(void);
#endif
