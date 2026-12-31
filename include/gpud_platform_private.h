/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_PLATFORM_PRIVATE_H
#define GPUD_PLATFORM_PRIVATE_H
#include "pie/gpud_platform.h"
#include "pie/gpud_driver.h"

enum { GPUD_DEVICE_DISPLAY, GPUD_DEVICE_GPU, GPUD_DEVICE_COUNT };
struct gpud_memory_budget {
    unsigned long long objects, bytes, object_limit, byte_limit;
};
struct gpud_io_timing {
    unsigned long long metadata_ns, scanout_ns, read_rpc_ns, write_rpc_ns;
};
struct gpud_hud_stage;
enum { GPUD_GPU_SUSPEND_NOTICE=1, GPUD_GPU_RESUME_NOTICE=2 };
#define GPUD_GPU_SUSPEND_DRAIN_NS 1000000000ULL
#define GPUD_MALI_SUSPEND_WAIT_NS 3000000000ULL
#define GPUD_GPU_RESUME_WAIT_NS 30000000000ULL
#define GPUD_GPU_RESUME_SLICE_NS 20000000L
struct gpud_gpu_suspend_ops {
    int (*quiesce)(unsigned long long deadline);
    int (*ack)(unsigned long long sequence,int refused);
    int (*resume)(unsigned int flags);
    unsigned long long (*now)(void);
};

void gpud_memory_budget(struct gpud_memory_budget *budget);
void gpud_get_counts(struct gpud_counts *counts);
unsigned int gpud_memory_errors(void);
void gpud_io_timing_get(struct gpud_io_timing *timing);
int gpud_irq_start(void);
void gpud_irq_stop(void);
void gpud_interrupt_latency(struct gpud_latency *latency);
unsigned int gpud_interrupt_errors(void);
int gpud_device_error(unsigned int role);
int gpud_device_fail(unsigned int role);
int gpud_connect(void);
int gpud_disconnect(void);
int gpud_platform_realtime_thread(void);
const void *gpud_thread_owner(void);
const void *gpud_thread_owner_set(const void *owner);
unsigned long long gpud_thread_count(void);
#define GPUD_AS(owner, call) ({ const void *gpud_prior_ = gpud_thread_owner_set(owner); __auto_type gpud_result_ = (call); \
    gpud_thread_owner_set(gpud_prior_); gpud_result_; })
#define GPUD_AS_VOID(owner, call) do { const void *gpud_prior_ = gpud_thread_owner_set(owner); call; \
    gpud_thread_owner_set(gpud_prior_); } while (0)
unsigned int gpud_scheduling_errors(void);
int gpud_platform_v3d_power(unsigned int operation, unsigned int *state);
int gpud_platform_mali_power(unsigned int operation, unsigned int *state);
int gpud_platform_mali_suspend(void);
int gpud_platform_adreno_power(unsigned int operation, unsigned int *state);
unsigned int gpud_memory_kernel_handle(void *memory);
int gpud_v3d_stay_powered(void);
unsigned long long gpud_gpu_resume_reset_count(void);
void gpud_gpu_resume_scope(unsigned int active);
int gpud_set_graphics(int graphics);
int gpud_console_buffer(unsigned int width, unsigned int height, struct gpud_framebuffer *fb, unsigned long long *bus);
int gpud_console_acquire_live(struct gpud_framebuffer *fb, unsigned long long *bus);
int gpud_console_shown(void);
void gpud_console_hidden(void);
void gpud_console_present(int presenting);
int gpud_display_surface(unsigned int port, struct gpud_surface *surface);
int gpud_display_surface_layout(unsigned int port, struct gpud_surface_layout *layout);
void gpud_surface_release(void *handle);
int gpud_display_unrecovered(void);
void gpud_retire_buffers(void);
int gpud_hud_stage_create(unsigned int output, unsigned int width, unsigned int height, struct gpud_hud_stage **stage);
int gpud_hud_stage_buffer(struct gpud_hud_stage *stage, unsigned int index, unsigned int *port,
    unsigned int *width, unsigned int *height);
unsigned int gpud_hud_stage_front(struct gpud_hud_stage *stage);
enum { GPUD_HUD_STAGE_DROP, GPUD_HUD_STAGE_ACCEPT, GPUD_HUD_STAGE_SPARE };
void gpud_hud_stage_finish(struct gpud_hud_stage *stage, unsigned int how);
void gpud_hud_off(unsigned int output);
void gpud_hud_submitted(unsigned int output, unsigned int changes);
unsigned int gpud_timelines_refs(void);
int gpud_gpu_limits_start(void);
int gpud_gpu_limit_set(unsigned long long total);
void gpud_gpu_budget_get(struct gpud_gpu_account *budget);
void gpud_gpu_budget_put(struct gpud_gpu_account *budget);
int gpud_gpu_budget_charge(struct gpud_gpu_account *budget, unsigned long long bytes);
void gpud_gpu_budget_uncharge(struct gpud_gpu_account *budget, unsigned long long bytes);
int gpud_gpu_budget_reserve(struct gpud_gpu_account *budget, unsigned long long bytes);
void gpud_gpu_budget_unreserve(struct gpud_gpu_account *budget, unsigned long long bytes);
void gpud_gpu_memory_counts(unsigned long long *buffers, unsigned long long *imports, unsigned long long *bytes);
void gpud_gpu_surface_info(struct gpud_gpu_surface_ref *surface);
unsigned long long gpud_gpu_dma_mask(void);
int gpud_gpu_measure_dma(void);
unsigned int gpud_gpu_release_chunk(void);
void gpud_gpu_retirement_held(unsigned int *objects, unsigned long long *bytes);
int gpud_gpu_retirement_pending(void);
int gpud_gpu_retire_powered(unsigned int state);
void gpud_gpu_mmu_active(void);
void gpud_gpu_mmu_disabled(void);
unsigned long long gpud_gpu_suspend_notices(void);
int gpud_gpu_suspend_step(const struct gpud_gpu_suspend_ops *ops);
int gpud_gpu_suspend_ack(unsigned long long sequence, int refused);
#endif
