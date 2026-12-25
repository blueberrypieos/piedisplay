/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_DISPLAY_BACKEND_H
#define GPUD_DISPLAY_BACKEND_H
#include "gpud_display_private.h"
#include "pie/gpud_driver.h"
int gpud_display_validate_state(const struct gpud_display_state *,void **);
void gpud_display_discard_state(void *);
int gpud_display_submit_state(const struct gpud_display_state *,void *);
int gpud_display_port_retain(unsigned int);
int gpud_display_holds_surface(unsigned int);
void gpud_release_display_retired(void);
void gpud_display_port_release(unsigned int);
extern const struct gpud_display_ops gpud_rkvop_display_ops, gpud_copy_display_ops;
void gpud_display_disable_native(void);
int gpud_display_start(void);
int gpud_display_stop(void);
int gpud_display_prepare(void);
int gpud_display_prepared(void);
int gpud_display_acquire(void);
void gpud_display_owned(void);
unsigned long long gpud_display_capabilities(void);
int gpud_display_recovery_ready(void);
int gpud_display_vblank(unsigned int,unsigned long long *,unsigned long long *,unsigned long long *);
int gpud_display_vblank_arm(unsigned int,unsigned long long,unsigned int);
int gpud_display_console_status(unsigned int *);
void gpud_display_evict(unsigned int);
int gpud_display_retired(unsigned long long);
void gpud_display_backend_stats(struct gpud_display_stats *);

int gpud_surface_lookup(unsigned int port, struct gpud_surface *surface);
int gpud_surface_describe(unsigned int port, struct gpud_surface *surface, struct gpud_surface_layout *layout);
int gpud_surface_ycbcr(unsigned int fourcc);
unsigned int gpud_surface_kernel_handle(void *handle);

int gpud_display_available(void);
int gpud_display_outputs(unsigned int index, struct gpud_display_output *output,
    unsigned int *count, unsigned long long *generation);
unsigned long long gpud_display_generation(void);

int gpud_display_planes(unsigned int, struct gpud_display_plane *, unsigned int *);
int gpud_display_hud_swap(unsigned int, unsigned int);
int gpud_display_poll(struct gpud_display_update *update);
unsigned long long gpud_display_deadline(void);
int gpud_display_close(void);
int gpud_display_release_terminal(void);
int gpud_display_service_start(void);
int gpud_display_service_step(void);
int gpud_display_service_stop(void);
int gpud_display_service_owns(void);
int gpud_display_restarting(void);
int gpud_native_display_kept(void);
void gpud_native_display_shown(int shown);
#endif
