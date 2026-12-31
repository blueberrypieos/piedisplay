/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */

#ifndef GPUD_DARWIN_H
#define GPUD_DARWIN_H
#include <IOKit/IOKitLib.h>
#include <pthread.h>
#include <PIEGfx.h>
#include "gpud_platform_private.h"

extern pthread_mutex_t gpud_memory_lock;

void gpud_io_timing_reset(void);
io_connect_t gpud_connection(void);
io_connect_t gpud_display_connection(void);
int gpud_native_display_release(void);
int gpud_native_display_result(void);
io_connect_t gpud_connection_for_target(unsigned int);
const PIEGfxInfo *gpud_role_info(unsigned int);
int gpud_target(unsigned int,PIEGfxTarget *);
int gpud_target_available(unsigned int);
void gpud_display_extended_target(const PIEGfxTarget *);
int gpud_gpu_mappings(unsigned int);
int gpud_gpu_interrupts_wait(void);
void gpud_adreno_kept_off(void);
void gpud_gpu_registers_transition(int active);
const PIEGfxInfo *gpud_device_info(void);
unsigned long long gpud_gpu_reset_count(void);
int gpud_regions_init(void);
void gpud_regions_fini(void);
void gpud_region_counts(void);
int gpud_irq_start_role(unsigned int);
void gpud_irq_stop_role(unsigned int);
void *gpud_irq_attach_index(unsigned int, void (*)(void *), void *);
void gpud_display_resume_notify(unsigned long long sequence);
void gpud_device_track(io_connect_t,unsigned int);
void gpud_device_untrack(io_connect_t);
kern_return_t gpud_device_method(io_connect_t,uint32_t,const uint64_t *,uint32_t,const void *,size_t,uint64_t *,uint32_t *,void *,size_t *);
kern_return_t gpud_device_scalar(io_connect_t,uint32_t,const uint64_t *,uint32_t,uint64_t *,uint32_t *);
kern_return_t gpud_device_structure(io_connect_t,uint32_t,const void *,size_t,void *,size_t *);
kern_return_t gpud_device_map(io_connect_t,uint32_t,mach_port_t,mach_vm_address_t *,mach_vm_size_t *,IOOptionBits);
#ifndef GPUD_DEVICE_RAW_CALLS
#define IOConnectCallMethod gpud_device_method
#define IOConnectCallScalarMethod gpud_device_scalar
#define IOConnectCallStructMethod gpud_device_structure
#define IOConnectMapMemory64 gpud_device_map
#endif
#endif
