/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef PIE_GPUD_H
#define PIE_GPUD_H
#include "gpud_platform_private.h"
#ifdef __cplusplus
extern "C" {
#endif
int gpud_process_check(void);
int gpud_connect_gpu(void);

int gpud_runtime_start(void);
int gpud_runtime_stop(void);
int gpud_graphics_start(void);
int gpud_graphics_stop(void);
int gpud_graphics_ready(void);
void gpud_console_quiesce(void);
int gpud_console_status(unsigned int *outputs);
int gpud_console_check(unsigned int *outputs);
int gpud_console_waiting(void);
unsigned long long gpud_console_short_count(void);
void gpud_console_defer(int defer);
int gpud_console_pending(void);

void gpud_retry_buffers(void);
void gpud_retry_soon(void);
unsigned long long gpud_retry_deadline(unsigned long long now);
unsigned long long gpud_retry_display_deadline(unsigned long long now);
unsigned int gpud_release_refusals(void);
unsigned int gpud_release_display_refusals(void);
void gpud_release_totals(unsigned long long *freed, unsigned long long *batches, unsigned long long *held, unsigned long long *slow);
void gpud_interrupt_stats(void);
#define GPUD_SHUTDOWN_SECONDS 5
#define GPUD_SHUTDOWN_ADRENO_SECONDS 15
int gpud_shutdown_install(void);
void gpud_shutdown_log(void);
void gpud_shutdown_adreno(int powered);
int gpud_shutdown_adreno_powered(void);
int gpud_selftest_shutdown(void);
int gpud_selftest_queue(void);
int gpud_job_loaded(void);
#define GPUD_RUN_NO_DISPLAY 1U
#define GPUD_RUN_NO_GPU 2U
#define GPUD_PIEGFX_WAIT_MS 10000U
#define GPUD_PIEGFX_POLL_MS 20U
#define GPUD_PIEGFX_ABSENT_POLL_MS 2000U
int gpud_piegfx_wait(unsigned int ms);
int gpud_piegfx_wait_absent(void);
int gpud_run(unsigned int disabled,unsigned long long started_ns);
#define GPUD_GPU_MAINTENANCE_SPACING_NS 250000000ULL
int gpud_v3d_power_configure(unsigned int soc);
void gpud_v3d_power_result(unsigned int operation,int called,int status,unsigned int state);
void gpud_v3d_power_summary(void);
void gpud_sleep_us(uint64_t us);
#ifdef __cplusplus
}
#endif
#endif
