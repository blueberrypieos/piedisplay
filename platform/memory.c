/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include <IOKit/IOKitLib.h>
#include <CoreFoundation/CFNumber.h>
#include <IOSurface/IOSurfacePIE.h>
#include <IOSurface/IOSurfaceUserClientABI.h>
#include <mach/mach_vm.h>
#include "gpud_display_backend.h"
#include "gpud_gpu_memory.h"
#include "gpud_gpu_backend.h"
#include "gpud_gpu_account.h"
#include "gpud_settings.h"
#include "gpud_trace.h"
#include "gpud_gpu_span.h"
#include "gpud_gpu_address.h"
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include "gpud_darwin.h"
#include "gpud_platform_private.h"
#include "PIEGfx.h"
#include <PIEBootFramebuffer.h>
#include <PIEGfxHVS.h>
#include "gpud.h"
#include "gpud_bootfb.h"
#include "gpud_sunxide.h"
#include "gpud_driver_host.h"
_Static_assert(kPIEGfxABIVersion == 1U, "PIEGfx ABI 1 required");

#include "io_scope.inc"

#include "memory_index.inc"

pthread_mutex_t gpud_memory_lock = PTHREAD_MUTEX_INITIALIZER;
#define memory_lock gpud_memory_lock
static pthread_mutex_t scanout_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t mapping_lock = PTHREAD_MUTEX_INITIALIZER;
static __thread struct gpud_io_timing io_timing;
void gpud_io_timing_reset(void) { memset(&io_timing, 0, sizeof(io_timing)); }
void gpud_io_timing_get(struct gpud_io_timing *timing) { *timing = io_timing; }
#define GPUD_GPU_DMA_MASK_DEFAULT ((1ULL<<30)-1)
static unsigned long long gpu_dma_mask=GPUD_GPU_DMA_MASK_DEFAULT;
static int gpu_target(unsigned int target) { return target==kPIEGfxTargetV3D || target==kPIEGfxTargetMali || target==kPIEGfxTargetAdreno; }
static int private_tables(unsigned int target) { return target==kPIEGfxTargetMali || target==kPIEGfxTargetAdreno; }
static unsigned int gpu_active=GPUD_GPU_TARGET_NONE;
static int dma_measured;
static unsigned int active_gpu_target(void) { return __atomic_load_n(&gpu_active,__ATOMIC_ACQUIRE); }
unsigned int gpud_gpu_active_target(void) { return active_gpu_target(); }
unsigned long long gpud_gpu_dma_mask(void)
{
    return __atomic_load_n(&gpu_dma_mask,__ATOMIC_ACQUIRE);
}
int gpud_gpu_set_dma_mask(unsigned long long mask)
{
    if (mask<((1ULL<<30)-1) || mask>gpud_gpu_address_mask(36) || (mask&(mask+1))) {
        fprintf(stderr,"pie-gpud: GPU DMA mask=%#llx expected contiguous low bits=30..36\n",mask);
        return -EINVAL;
    }
    __atomic_store_n(&gpu_dma_mask,mask,__ATOMIC_RELEASE);
    return 0;
}
static uint64_t next_address = 1ULL << 44;
static io_connect_t connection, display_connection;
static int console_may_show=1;
static __thread int console_presenting;
static int native_release_error,native_kept,native_shown=1;
static PIEGfxInfo role_infos[2];
static int gpu_registers_live;
static pthread_rwlock_t register_access=PTHREAD_RWLOCK_INITIALIZER;
static int gpu_registers_transition;
static pthread_t gpu_registers_owner;
static pthread_cond_t gpu_registers_settled=PTHREAD_COND_INITIALIZER;
#define GPU_REGISTER_WAIT_NS 5000000000ULL
static PIEGfxInfo device_info;
static struct memory *console_memory;
static unsigned int memory_errors;
#ifdef kPIEGfxRetainedMemoryKey
#define GPUD_RETAINED_MEMORY_KEY kPIEGfxRetainedMemoryKey
#define GPUD_RETAINED_COUNT_KEY kPIEGfxRetainedCountKey
#define GPUD_RETAINED_BYTES_KEY kPIEGfxRetainedBytesKey
#else
#define GPUD_RETAINED_MEMORY_KEY "PIEGfxRetainedMemory"
#define GPUD_RETAINED_COUNT_KEY "Count"
#define GPUD_RETAINED_BYTES_KEY "Bytes"
#endif
static uint64_t display_pool_capacity;
static void trace_release_refusal(const PIEGfxMemoryInfo *info);
io_connect_t gpud_connection(void) { return connection; }
io_connect_t gpud_display_connection(void) { return display_connection; }
io_connect_t gpud_connection_for_target(unsigned int target)
{ return gpu_target(target)?connection:display_connection; }
const PIEGfxInfo *gpud_role_info(unsigned int role)
{ return &role_infos[role==kPIEGfxGPUClient]; }
static pthread_mutex_t target_lock=PTHREAD_MUTEX_INITIALIZER;
static PIEGfxTarget extended_target, adreno_target;
void gpud_display_extended_target(const PIEGfxTarget *target)
{
    pthread_mutex_lock(&target_lock);
    if (target) extended_target=*target;
    else memset(&extended_target,0,sizeof(extended_target));
    pthread_mutex_unlock(&target_lock);
}
int gpud_target(unsigned int device,PIEGfxTarget *out)
{
    const PIEGfxTarget *found=NULL;
    pthread_mutex_lock(&target_lock);
    if (device==kPIEGfxTargetAdreno) found=adreno_target.roles?&adreno_target:NULL;
    else if (device>=kPIEGfxTargetCount) found=extended_target.roles && extended_target.device==device?&extended_target:NULL;
    else for (unsigned int i=0;i<device_info.targetCount && !found;i++)
        if (device_info.targets[i].device==device) found=&device_info.targets[i];
    if (found && out) *out=*found;
    pthread_mutex_unlock(&target_lock);
    return found!=NULL;
}
int gpud_target_available(unsigned int device)
{
    PIEGfxTarget target;
    return gpud_target(device,&target) && (target.flags&(kPIEGfxTargetAvailable|kPIEGfxTargetRetirementReady))==
        (kPIEGfxTargetAvailable|kPIEGfxTargetRetirementReady);
}
static unsigned int display_target(void)
{
    return gpud_target_available(kPIEGfxTargetDE33)?kPIEGfxTargetDE33:
        gpud_target_available(kPIEGfxTargetOVL)?kPIEGfxTargetOVL:
        gpud_target_available(kPIEGfxTargetVOP2)?kPIEGfxTargetVOP2:kPIEGfxTargetHVS;
}
const PIEGfxInfo *gpud_device_info(void) { return &device_info; }
int gpud_platform_target(unsigned int device,struct gpud_target_info *info)
{
    unsigned int active=active_gpu_target();
    if (device==GPUD_TARGET_GPU) device=active;
    PIEGfxTarget target;
    memset(info,0,sizeof(*info));
    if (device==GPUD_GPU_TARGET_NONE || !gpud_target(device,&target)) return -ENODEV;
    info->flags=target.flags;
    info->dma_mask=target.dmaAddressMask;
    if (device==active) {
        info->dma_mask=gpud_gpu_dma_mask();
        if (gpud_v3d_stay_powered()) info->flags|=GPUD_TARGET_KEEP_POWERED;
    }
    return 0;
}
int gpud_gpu_target_set(unsigned int device)
{
    PIEGfxTarget target;
    int found=gpu_target(device) && gpud_target(device,&target);
    __atomic_store_n(&gpu_active,found?device:GPUD_GPU_TARGET_NONE,__ATOMIC_RELEASE);
    __atomic_store_n(&gpu_dma_mask,found?target.dmaAddressMask:GPUD_GPU_DMA_MASK_DEFAULT,__ATOMIC_RELEASE);
    __atomic_store_n(&dma_measured,0,__ATOMIC_RELEASE);
    return found && gpud_target_available(device);
}
unsigned int gpud_memory_errors(void) { return __atomic_load_n(&memory_errors, __ATOMIC_RELAXED); }

int gpud_process_check(void)
{
    if (getpagesize() != kPIEGfxMappingPageSize) {
        fprintf(stderr, "pie-gpud: requires 16384-byte process pages, found %d\n", getpagesize());
        return 78;
    }
    if (geteuid() != 0) {
        fprintf(stderr, "pie-gpud: root is required\n");
        return 77;
    }
    return 0;
}
static int regions_init_role(io_connect_t,const PIEGfxInfo *);
static void regions_abort_role(unsigned int);
static int withdraw_native_client(void);
static int close_native_client(io_connect_t);
static void merge_info(void)
{
    if (gpud_graphics_ready()) return;
    pthread_mutex_lock(&target_lock);
    memset(&device_info,0,sizeof(device_info));
    device_info.version=kPIEGfxABIVersion; device_info.size=sizeof(device_info);
    for (unsigned int role=0;role<2;role++) {
        const PIEGfxInfo *info=&role_infos[role];
        if (!info->version) continue;
        device_info.soc=info->soc; device_info.conditions|=info->conditions;
        device_info.regionCount+=info->regionCount; device_info.interruptCount+=info->interruptCount;
        for (unsigned int i=0;i<info->targetCount;i++) device_info.targets[device_info.targetCount++]=info->targets[i];
    }
    pthread_mutex_unlock(&target_lock);
}
static void mali_spaces_set(int granted);
static void negotiate_mali_spaces(io_connect_t client)
{
    uint64_t wanted=kPIEGfxExtensionMaliAddressSpaces|kPIEGfxExtensionGPUSuspend,granted=0;
    uint32_t count=1;
    kern_return_t error=IOConnectCallScalarMethod(client,kPIEGfxNegotiateExtensions,&wanted,1,&granted,&count);
    int valid=!error && count==1 && !(granted&~wanted);
    int enabled=valid && (granted&kPIEGfxExtensionMaliAddressSpaces);
    mali_spaces_set(enabled);
    fprintf(stderr,"pie-gpud: Mali per-address-space release=%d suspend step=%d result=%#x granted=%#llx\n",
        enabled,valid && (granted&kPIEGfxExtensionGPUSuspend)!=0,error,granted);
}
static int adreno_read(io_connect_t client,PIEGfxTarget *out)
{
    PIEGfxInfoExtended info={0}; size_t size=sizeof(info);
    kern_return_t error=IOConnectCallStructMethod(client,kPIEGfxGetInfoExtended,NULL,0,&info,&size);
    if (error || size!=sizeof(info) || info.version!=kPIEGfxInfoExtendedVersion || info.size!=size ||
        info.soc!=kPIEGfxSoCSM8250 || !(info.extensions&kPIEGfxExtensionAdreno) ||
        info.targetCount>kPIEGfxExtendedTargetCount) return -EIO;
    const PIEGfxTarget *found=NULL;
    for (unsigned int i=0;i<info.targetCount;i++) {
        const PIEGfxTarget *target=&info.targets[i];
        if (target->device!=kPIEGfxTargetAdreno) continue;
        if (found || target->roles!=kPIEGfxRoleGPU || !target->dmaAddressMask || target->coherency>kPIEGfxCoherent) return -EIO;
        found=target;
    }
    if (!found) return -ENODEV;
    *out=*found;
    return 0;
}
static void adreno_set(const PIEGfxTarget *target)
{
    pthread_mutex_lock(&target_lock);
    adreno_target=*target;
    pthread_mutex_unlock(&target_lock);
}
void gpud_adreno_kept_off(void)
{
    pthread_mutex_lock(&target_lock);
    if (adreno_target.roles) {
        adreno_target=(PIEGfxTarget){0};
        fprintf(stderr,"pie-gpud: Adreno kept off until restart. Continuing without a GPU.\n");
    }
    pthread_mutex_unlock(&target_lock);
}
static void adreno_check_node(const PIEGfxRegion *region)
{
    if (region->regIndex || strcmp(region->compatible,"qcom,adreno")) return;
    io_registry_entry_t node=IORegistryEntryFromPath(kIOMainPortDefault,region->nodePath);
    if (!node) return;
    CFTypeRef kept=IORegistryEntryCreateCFProperty(node,CFSTR("pie,adreno-kept-off"),kCFAllocatorDefault,0);
    IOObjectRelease(node);
    if (kept) {
        CFRelease(kept);
        gpud_adreno_kept_off();
    }
}
static void negotiate_adreno(io_connect_t client)
{
    uint64_t wanted=kPIEGfxExtensionAdreno,granted=0;
    uint32_t count=1;
    PIEGfxTarget target={0};
    kern_return_t error=IOConnectCallScalarMethod(client,kPIEGfxNegotiateExtensions,&wanted,1,&granted,&count);
    int status=error || count!=1 || granted!=wanted?-ENODEV:adreno_read(client,&target);
    if (!status) adreno_set(&target);
    fprintf(stderr,"pie-gpud: Adreno target status=%d result=%#x granted=%#llx flags=%#x mask=%#llx\n",
        status,error,granted,target.flags,target.dmaAddressMask);
}
static int connect_type(unsigned int client_type)
{
    if (gpud_device_error(client_type==kPIEGfxGPUClient?GPUD_DEVICE_GPU:GPUD_DEVICE_DISPLAY)) return 78;
    int status=gpud_process_check(); if (status) return status;
    io_connect_t *slot=client_type==kPIEGfxGPUClient?&connection:&display_connection;
    if (*slot) return 0;
    io_service_t service=IOServiceGetMatchingService(kIOMainPortDefault,IOServiceMatching(kPIEGfxControllerClass));
    if (!service) return 69;
    io_connect_t client=0;
    kern_return_t error=IOServiceOpen(service,mach_task_self(),client_type,&client);
    IOObjectRelease(service);
    if (error) return error==kIOReturnBusy || error==kIOReturnExclusiveAccess?75:77;
    gpud_device_track(client,client_type);
    PIEGfxInfo info={0}; size_t size=sizeof(info);
    error=IOConnectCallStructMethod(client,kPIEGfxGetInfo,NULL,0,&info,&size);
    unsigned int seen=0,expected=1U<<client_type;
    int valid=!error && size==sizeof(info) && info.version==kPIEGfxABIVersion && info.size==size &&
        info.targetCount<=kPIEGfxTargetCount && info.regionCount<=256 && info.interruptCount<=128 && !info.reserved;
    for (unsigned int i=0;valid && i<info.targetCount;i++) {
        const PIEGfxTarget *target=&info.targets[i];
        valid=target->device<kPIEGfxTargetCount && gpu_target(target->device)==(client_type==kPIEGfxGPUClient) && target->roles==expected && target->dmaAddressMask &&
            !(seen&(1U<<target->device)) && target->coherency<=kPIEGfxCoherent;
        if (valid) seen|=1U<<target->device;
    }
    if (!valid) {
        if (client_type==kPIEGfxDisplayClient) close_native_client(client);
        else { gpud_device_untrack(client); IOServiceClose(client); }
        return 78;
    }
    *slot=client; role_infos[client_type==kPIEGfxGPUClient]=info; merge_info();
    if (client_type==kPIEGfxDisplayClient) { native_release_error=native_kept=0; native_shown=1; console_may_show=1; }
    if (client_type==kPIEGfxGPUClient) {
        PIEGfxTarget target;
        if (info.soc==kPIEGfxSoCSM8250) negotiate_adreno(client);
        if (gpud_target(active_gpu_target(),&target)) __atomic_store_n(&gpu_dma_mask,target.dmaAddressMask,__ATOMIC_RELEASE);
        __atomic_store_n(&dma_measured,0,__ATOMIC_RELEASE);
        if (gpud_target(kPIEGfxTargetMali,NULL)) negotiate_mali_spaces(client);
    }
    io_registry_entry_t chosen=IORegistryEntryFromPath(kIOMainPortDefault,"IODeviceTree:/chosen");
    if (chosen && !display_pool_capacity) {
        CFTypeRef property=IORegistryEntryCreateCFProperty(chosen,CFSTR("pieboot,display-pool"),kCFAllocatorDefault,0);
        if (property && CFGetTypeID(property)==CFDataGetTypeID() && CFDataGetLength(property)==16) {
            uint64_t range[2]; memcpy(range,CFDataGetBytePtr(property),sizeof(range));
            if (range[0]<=UINT64_MAX-range[1]) display_pool_capacity=range[1];
        }
        if (property) CFRelease(property);
    }
    if (chosen) IOObjectRelease(chosen);
    fprintf(stderr,"pie-gpud: native role=%u targets=%u regions=%u interrupts=%u\n",client_type,info.targetCount,info.regionCount,info.interruptCount);
    if (!regions_init_role(client,&info)) return 0;
    regions_abort_role(expected);
    if (client_type==kPIEGfxDisplayClient) withdraw_native_client();
    else { gpud_device_untrack(client); IOServiceClose(client); }
    *slot=0;
    if (client_type==kPIEGfxGPUClient) adreno_set(&(PIEGfxTarget){0});
    memset(&role_infos[client_type==kPIEGfxGPUClient],0,sizeof(info)); merge_info();
    return 78;
}
int gpud_connect(void)
{
    if (native_release_error) return native_release_error;
    gpud_bootfb_start();
    int admitted=gpud_sunxide_admit();
    if (admitted<0) return 78;
    if (gpud_bootfb_native_begin()) return 78;
    int error=connect_type(kPIEGfxDisplayClient);
    if (!error && admitted) error=gpud_sunxide_negotiate(display_connection);
    if (!error) error=gpud_irq_start_role(GPUD_DEVICE_DISPLAY);
    if (error && display_connection) gpud_native_display_release();
    return error;
}
int gpud_connect_gpu(void) { return connect_type(kPIEGfxGPUClient); }
static int piegfx_published(void)
{
    io_service_t service=IOServiceGetMatchingService(kIOMainPortDefault,IOServiceMatching(kPIEGfxControllerClass));
    if (!service) return 0;
    IOObjectRelease(service);
    return 1;
}
int gpud_piegfx_wait(unsigned int ms)
{
    for (unsigned int waited=0;;waited+=GPUD_PIEGFX_POLL_MS) {
        if (gpud_should_stop()) return -1;
        if (piegfx_published()) {
            if (waited) fprintf(stderr,"pie-gpud: PIEGfx published after waited_ms=%u\n",waited);
            return 1;
        }
        if (waited>=ms) return 0;
        nanosleep(&(struct timespec){.tv_nsec=(long)GPUD_PIEGFX_POLL_MS*1000000L},NULL);
    }
}
int gpud_piegfx_wait_absent(void)
{
    while (!gpud_should_stop()) {
        if (piegfx_published()) return 1;
        nanosleep(&(struct timespec){.tv_sec=GPUD_PIEGFX_ABSENT_POLL_MS/1000U},NULL);
    }
    return -1;
}

void gpud_display_memory(struct gpud_display_memory *memory)
{
    *memory = (struct gpud_display_memory){ .pool_capacity = display_pool_capacity,
        .client_limit = kPIEGfxClientMemoryLimit };
    pthread_mutex_lock(&memory_lock);
    for (struct memory *m = memories; m; m = m->next) {
        if (m->kind == 2) memory->console_bytes += m->info.length;
        else if (m->kind == 0 && m->info.handle) memory->buffer_bytes += m->info.length;
    }
    pthread_mutex_unlock(&memory_lock);
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOSurfaceRoot"));
    CFTypeRef value = service ? IORegistryEntryCreateCFProperty(service, CFSTR("IOSurfaceDisplayPool"), kCFAllocatorDefault, 0) : NULL;
    if (service) IOObjectRelease(service);
    if (value && CFGetTypeID(value) == CFDictionaryGetTypeID()) {
        const CFStringRef keys[] = { CFSTR("Size"), CFSTR("Free"), CFSTR("LargestFree") };
        uint64_t values[3] = {0};
        int valid = 1;
        for (unsigned int i = 0; i < 3; i++) {
            CFTypeRef number = CFDictionaryGetValue(value, keys[i]);
            int64_t bytes = -1;
            if (!number || CFGetTypeID(number) != CFNumberGetTypeID() ||
                !CFNumberGetValue(number, kCFNumberSInt64Type, &bytes) || bytes < 0) valid = 0;
            else values[i] = (uint64_t)bytes;
        }
        if (valid && values[2] <= values[1] && values[1] <= values[0]) {
            memory->pool_capacity = values[0];
            memory->pool_free = values[1];
            memory->largest_free = values[2];
            memory->pool_stats = 1;
        }
    }
    if (value) CFRelease(value);
    service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(kPIEGfxControllerClass));
    value = service ? IORegistryEntryCreateCFProperty(service, CFSTR(GPUD_RETAINED_MEMORY_KEY), kCFAllocatorDefault, 0) : NULL;
    if (service) IOObjectRelease(service);
    if (value && CFGetTypeID(value) == CFDictionaryGetTypeID()) {
        const CFStringRef keys[] = { CFSTR(GPUD_RETAINED_COUNT_KEY), CFSTR(GPUD_RETAINED_BYTES_KEY) };
        int64_t values[2] = { -1, -1 };
        for (unsigned int i = 0; i < 2; i++) {
            CFTypeRef number = CFDictionaryGetValue(value, keys[i]);
            if (!number || CFGetTypeID(number) != CFNumberGetTypeID() ||
                !CFNumberGetValue(number, kCFNumberSInt64Type, &values[i])) values[i] = -1;
        }
        if (values[0] >= 0 && values[1] >= 0) {
            memory->retained_count = (uint64_t)values[0];
            memory->retained_bytes = (uint64_t)values[1];
            memory->retained_stats = 1;
        }
    }
    if (value) CFRelease(value);
}

static int register_memory(struct memory *m)
{
    if (m->length > UINT64_MAX - 16383)
        return -1;
    uint64_t span = (m->length + 16383) & ~16383ULL;
    if (m->segments) {
        m->bus_ranges=calloc(m->info.segmentCount,sizeof(*m->bus_ranges));
        if (!m->bus_ranges) return -1;
    }
    pthread_mutex_lock(&memory_lock);
    if (next_address > UINT64_MAX - span || next_address + span > UINT64_MAX - 16384) {
        pthread_mutex_unlock(&memory_lock);
        free(m->bus_ranges);
        m->bus_ranges=NULL;
        return -1;
    }
    m->address = next_address;
    next_address += span + 16384;
    memory_link(m);
    pthread_mutex_unlock(&memory_lock);
    return 0;
}

static struct memory *allocate_software(size_t length)
{
    if (!length)
        return NULL;
    struct memory *m = calloc(1, sizeof(*m));
    if (!m)
        return NULL;
    if (posix_memalign(&m->va, 16384, length)) {
        free(m);
        return NULL;
    }
    memset(m->va, 0, length);
    m->length = length;
    if (register_memory(m)) {
        free(m->va);
        free(m);
        return NULL;
    }
    return m;
}

static io_connect_t surface_client;

static void surface_drop(unsigned int id)
{
    uint64_t input=id;
    kern_return_t error=IOConnectCallScalarMethod(surface_client,kIOSurfaceABIRelease,&input,1,NULL,NULL);
    if (error) {
        fprintf(stderr,"pie-gpud: surface release id=%u result=%#x expected=0\n",id,error);
        __atomic_add_fetch(&memory_errors,1,__ATOMIC_RELAXED);
    }
}

static int surface_hold(unsigned int port,IOSurfaceABIInfo *info)
{
    if (!port) return -EINVAL;
    pthread_mutex_lock(&mapping_lock);
    if (!surface_client) {
        io_service_t service=IOServiceGetMatchingService(kIOMainPortDefault,IOServiceMatching(kIOSurfaceRootServiceClass));
        if (service) {
            io_connect_t client=0;
            if (!IOServiceOpen(service,mach_task_self(),0,&client)) surface_client=client;
            IOObjectRelease(service);
        }
    }
    io_connect_t client=surface_client;
    pthread_mutex_unlock(&mapping_lock);
    if (!client) return -EIO;
    uint64_t input=port;
    size_t size=sizeof(*info);
    *info=(IOSurfaceABIInfo){0};
    kern_return_t error=IOConnectCallMethod(client,kIOSurfaceABILookupPort,&input,1,NULL,0,NULL,NULL,info,&size);
    if (error) return error==kIOReturnNoMemory?-ENOMEM:error==kIOReturnNoResources?-ENOSPC:-EINVAL;
    if (size!=sizeof(*info) || !info->id || info->geometry.version!=kIOSurfaceABIVersion) {
        if (info->id) surface_drop(info->id);
        return -EIO;
    }
    return 0;
}

static int surface_unmap(struct memory *m)
{
    mach_vm_address_t address=(mach_vm_address_t)m->mapping;
    kern_return_t error=m->surface_pool?mach_vm_deallocate(mach_task_self(),address,m->mapping_length):
        IOConnectUnmapMemory64(surface_client,m->identity,mach_task_self(),address);
    if (error) {
        fprintf(stderr,"pie-gpud: surface unmap id=%u result=%#x expected=0\n",m->identity,error);
        __atomic_add_fetch(&memory_errors,1,__ATOMIC_RELAXED);
        return -EIO;
    }
    memory_va(m,NULL);
    m->mapping_live=0;
    m->mapping=NULL;
    m->mapping_length=0;
    return 0;
}

static int surface_map(struct memory *m)
{
    if (m->va) return 0;
    if (m->mapping_live && surface_unmap(m)) return -EIO;
    mach_vm_address_t address=0;
    mach_vm_size_t length=0;
    uint32_t count=2;
    kern_return_t error;
    if (m->surface_pool) {
        uint64_t input[]={m->identity,0},out[2]={0};
        error=IOConnectCallScalarMethod(surface_client,kIOSurfaceABIMap,input,2,out,&count);
        address=out[0];
        length=count==2 ? out[1] : m->length;
    } else {
        error=IOConnectMapMemory64(surface_client,m->identity,mach_task_self(),&address,&length,kIOMapAnywhere);
    }
    if (error) return error==kIOReturnNoMemory?-ENOMEM:-EIO;
    if (!address) return -EIO;
    m->mapping_live=1;
    m->mapping=(void *)address;
    m->mapping_length=length;
    if (count!=2 || (address&16383) || length!=m->length) {
        surface_unmap(m);
        return -EIO;
    }
    memory_va(m,m->mapping);
    return 0;
}

static kern_return_t surface_lock_method(struct memory *m,unsigned int method)
{
    uint64_t input[]={m->identity,0},seed;
    uint32_t count=1;
    return IOConnectCallScalarMethod(surface_client,method,input,2,&seed,&count);
}

static int surface_cpu_begin(struct memory *m)
{
    if (!m || !m->identity || m->deferred || m->releasing) return -EINVAL;
    if (m->maps==UINT_MAX) return -EOVERFLOW;
    if (!m->maps) {
        int error=surface_map(m);
        if (error) return error;
        kern_return_t result=surface_lock_method(m,kIOSurfaceABILock);
        if (!result) {
            PIEGfxSyncBufferRequest request={m->info.handle,kPIEGfxSyncInvalidate,0,m->length};
            result=IOConnectCallStructMethod(connection,kPIEGfxSyncBuffer,&request,sizeof(request),NULL,NULL);
            if (result) surface_lock_method(m,kIOSurfaceABIUnlock);
        }
        if (result) {
            if (!m->keep_va) surface_unmap(m);
            return -EIO;
        }
    }
    m->maps++;
    return 0;
}

static void surface_cpu_end(struct memory *m)
{
    if (!m || !m->identity || !m->maps) gpud_platform_panic("pie-gpud: unbalanced CPU surface access");
    if (--m->maps) return;
    PIEGfxSyncBufferRequest request={m->info.handle,kPIEGfxSyncClean,0,m->length};
    kern_return_t error=IOConnectCallStructMethod(connection,kPIEGfxSyncBuffer,&request,sizeof(request),NULL,NULL);
    kern_return_t unlocked=surface_lock_method(m,kIOSurfaceABIUnlock);
    if (!error) error=unlocked;
    if (error) {
        fprintf(stderr,"pie-gpud: GPU CPU surface unlock result=%#x expected=0 handle=%u\n",error,m->info.handle);
        if (error!=kIOReturnNotReady) __atomic_add_fetch(&memory_errors,1,__ATOMIC_RELAXED);
    }
    if (!m->keep_va) surface_unmap(m);
}

#include "release.inc"

int gpud_gpu_measure_dma(void)
{
    if (__atomic_load_n(&dma_measured,__ATOMIC_ACQUIRE)) return 0;
    if (active_gpu_target()==kPIEGfxTargetAdreno) {
        PIEGfxTarget target;
        int error=adreno_read(connection,&target);
        if (error) return error;
        unsigned int ready=kPIEGfxTargetAvailable|kPIEGfxTargetRetirementReady;
        if ((target.flags&ready)!=ready) return -ENODEV;
        error=gpud_gpu_set_dma_mask(target.dmaAddressMask);
        if (!error) {
            adreno_set(&target);
            __atomic_store_n(&dma_measured,1,__ATOMIC_RELEASE);
        }
        return error;
    }
    PIEGfxInfo info={0}; size_t size=sizeof(info);
    if (IOConnectCallStructMethod(connection,kPIEGfxGetInfo,NULL,0,&info,&size) || size!=sizeof(info) ||
        info.version!=kPIEGfxABIVersion || info.size!=size || info.targetCount>kPIEGfxTargetCount) return -EIO;
    for (unsigned int i=0;i<info.targetCount;i++) if (info.targets[i].device==active_gpu_target()) {
        const PIEGfxTarget *target=&info.targets[i];
        if (!(target->flags&kPIEGfxTargetAvailable) || !target->dmaAddressMask) return -ENODEV;
        pthread_mutex_lock(&target_lock);
        for (unsigned int j=0;j<device_info.targetCount;j++) if (device_info.targets[j].device==target->device)
            device_info.targets[j]=*target;
        pthread_mutex_unlock(&target_lock);
        int error=gpud_gpu_set_dma_mask(target->dmaAddressMask);
        if (!error) __atomic_store_n(&dma_measured,1,__ATOMIC_RELEASE);
        return error;
    }
    return -ENODEV;
}

static int gpu_buffer_dma_mask(struct memory *m, uint64_t *mask)
{
    PIEGfxGetSegmentsRequest request = { m->info.handle, 0, 1, 0 };
    PIEGfxSegments reach = {0};
    size_t n = sizeof(reach);
    kern_return_t error = IOConnectCallStructMethod(gpud_connection_for_target(m->info.target), kPIEGfxGetSegments,
        &request, sizeof(request), &reach, &n);
    PIEGfxTarget copy;
    const PIEGfxTarget *target=gpud_target(m->info.target,&copy)?&copy:NULL;
    bool verified=target && (target->flags&kPIEGfxTargetReachVerified) &&
        reach.flags==kPIEGfxDMAReachVerified && reach.dmaAddressMask==target->dmaAddressMask &&
        reach.dmaAddressMask==gpud_gpu_address_mask(reach.physicalAddressBits);
    bool conservative=target && (m->info.target==kPIEGfxTargetMali || !(target->flags&kPIEGfxTargetReachVerified)) &&
        reach.flags==kPIEGfxDMAReachConservative && !reach.physicalAddressBits && reach.dmaAddressMask==target->dmaAddressMask;
    if (error || n != sizeof(reach) || reach.version != device_info.version ||
        reach.size != n || reach.handle != m->info.handle || reach.first ||
        reach.count != 1 || reach.totalCount != 1 ||
        reach.segments[0].busAddress != m->info.busAddress || reach.segments[0].length != m->info.length ||
        (!verified && !conservative) || !reach.dmaAddressMask) {
        fprintf(stderr, "pie-gpud: GPU allocation DMA reach handle=%u result=%#x bytes=%zu expected=%zu mask=%#llx pa_bits=%u flags=%#x expected valid segment and reach\n",
            m->info.handle, error, n, sizeof(reach), reach.dmaAddressMask, reach.physicalAddressBits, reach.flags);
        return -EIO;
    }
    *mask = reach.dmaAddressMask;
    return 0;
}

static int gpu_segments(struct memory *m);
static struct memory *allocate_device_buffer_owned(size_t length, uint64_t bus_mask, unsigned int target,
    void (*retired)(void *),void *context,int cached,int scattered)
{
    io_connect_t client=gpud_connection_for_target(target);
    if (!client || !length || length > kPIEGfxClientMemoryLimit) {
        if (retired) retired(context);
        errno=ENOMEM; return NULL;
    }
    struct memory *m = calloc(1, sizeof(*m));
    if (!m) {
        if (retired) retired(context);
        errno=ENOMEM; return NULL;
    }
    m->accounted=gpu_target(target)?((uint64_t)length+16383)&~16383ULL:0;
    int charged=m->accounted?gpud_gpu_device_charge(m->accounted):0;
    if (charged) {
        free(m); if (retired) retired(context);
        errno=charged==-ENOSPC?ENOSPC:ENOMEM; return NULL;
    }
    m->retired=retired; m->retired_context=context; m->retired_owner=gpud_thread_owner(); m->gpu_exposed=retired!=NULL || private_tables(target);
    unsigned int contiguous=!scattered;
    PIEGfxAllocateBufferRequest request = { length, target,
        (contiguous?kPIEGfxBufferContiguous:0) | (cached ? kPIEGfxBufferCached : kPIEGfxBufferWriteCombined) };
    m->cached_table=cached;
    size_t n = sizeof(m->info);
    uint64_t start = gpud_platform_uptime_ns();
    kern_return_t error = IOConnectCallStructMethod(client, kPIEGfxAllocateBuffer,
        &request, sizeof(request), &m->info, &n);
    uint64_t elapsed = gpud_platform_uptime_ns() - start;
    if (error) {
        struct gpud_display_memory owned;
        gpud_display_memory(&owned);
        fprintf(stderr, "pie-gpud: AllocateBuffer result=%#x expected=0 target=%u contiguous=%u requested_bytes=%zu rounded_bytes=%llu pool_capacity_bytes=%llu pool_stats=%u free_bytes=%llu largest_free_bytes=%llu buffer_bytes=%llu retained_console_bytes=%llu client_limit_bytes=%llu\n",
            error, target, contiguous, length, ((uint64_t)length + 16383) & ~16383ULL, owned.pool_capacity,
            owned.pool_stats, owned.pool_free, owned.largest_free, owned.buffer_bytes, owned.console_bytes, owned.client_limit);
        gpud_gpu_device_uncharge(m->accounted); free(m);
        if (retired) retired(context);
        errno=ENOMEM; return NULL;
    }
    uint64_t handle = m->info.handle;
    if (n != sizeof(m->info) || m->info.version != device_info.version || m->info.size != n ||
        !handle || handle > UINT32_MAX - kPIEGfxBufferBase || m->info.target != target ||
        m->info.length < length || m->info.length > kPIEGfxClientMemoryLimit ||
        (m->info.length & 16383) || (m->info.flags & ~kPIEGfxMemoryContiguous) ||
        (contiguous && (m->info.flags!=kPIEGfxMemoryContiguous || m->info.segmentCount!=1)) ||
        !m->info.segmentCount || m->info.cachePolicy != (cached?kPIEGfxCacheCached:kPIEGfxCacheWriteCombined)) {
        fprintf(stderr, "pie-gpud: invalid allocation bytes=%zu expected=%zu version=%u expected=%u size=%u handle=%u target=%u expected=%u length=%llu minimum=%zu maximum=%llu flags=%#x expected=%#x segments=%u expected=1 bus=%#llx mask=%#llx\n",
            n, sizeof(m->info), m->info.version, device_info.version, m->info.size, m->info.handle,
            m->info.target, target, m->info.length, length, kPIEGfxClientMemoryLimit,
            m->info.flags, kPIEGfxMemoryContiguous, m->info.segmentCount, m->info.busAddress, bus_mask);
        __atomic_add_fetch(&memory_errors, 1, __ATOMIC_RELAXED);
        goto fail;
    }
    if (target == kPIEGfxTargetV3D) {
        uint64_t mask;
        if (gpu_buffer_dma_mask(m, &mask)) {
            __atomic_add_fetch(&memory_errors, 1, __ATOMIC_RELAXED);
            goto fail;
        }
        if (bus_mask > mask) bus_mask = mask;
    }
    m->length=m->info.length;
    if (!contiguous) {
        if (gpu_segments(m)) goto fail;
        for (unsigned int i=0;i<m->info.segmentCount;i++)
            if (!gpud_gpu_address_fits(m->segments[i].bus,m->segments[i].length,bus_mask)) goto fail;
    } else if (!gpud_gpu_address_fits(m->info.busAddress,m->info.length,bus_mask)) {
        fprintf(stderr,"pie-gpud: buffer DMA reach target=%u bus=%#llx bytes=%llu mask=%#llx result=%d expected=0\n",
            target,m->info.busAddress,m->info.length,bus_mask,-ERANGE);
        if (target!=kPIEGfxTargetV3D) __atomic_add_fetch(&memory_errors,1,__ATOMIC_RELAXED);
        goto fail;
    }
    mach_vm_address_t address = 0;
    mach_vm_size_t size = 0;
    error = IOConnectMapMemory64(client, kPIEGfxBufferBase + (uint32_t)handle,
        mach_task_self(), &address, &size, kIOMapAnywhere);
    if (error) {
        fprintf(stderr, "pie-gpud: map buffer: 0x%x\n", error);
        goto fail;
    }
    if (!address || size != m->info.length || (address & 16383)) {
        IOConnectUnmapMemory64(client, kPIEGfxBufferBase + (uint32_t)handle, mach_task_self(), address);
        goto fail;
    }
    m->va = (void *)address;
    m->length = size;
    if (register_memory(m)) {
        IOConnectUnmapMemory64(client, kPIEGfxBufferBase + (uint32_t)handle, mach_task_self(), address);
        goto fail;
    }
    fprintf(stderr, "pie-gpud: AllocateBuffer handle=%u requested_bytes=%zu allocation_bytes=%llu bus=%#llx start_ns=%llu duration_ns=%llu\n",
        m->info.handle, length, m->info.length, m->info.busAddress, start, elapsed);
    return m;
fail:
    if (handle) {
        m->va = NULL;
        pthread_mutex_lock(&memory_lock);
        memory_link(m);
        release_memory_locked(m);
        pthread_mutex_unlock(&memory_lock);
    } else {
        gpud_gpu_device_uncharge(m->accounted); free(m);
        if (retired) retired(context);
    }
    errno=ENOMEM;
    return NULL;
}
static struct memory *allocate_device_buffer(size_t length,uint64_t mask,unsigned int target)
{
    return allocate_device_buffer_owned(length,mask,target,NULL,NULL,0,target==kPIEGfxTargetMali);
}

static struct memory *allocate_buffer(size_t length, uint64_t mask)
{
    return allocate_device_buffer(length, mask, display_target());
}
static unsigned long long charge_bytes(unsigned long long length) { return (length+16383)&~16383ULL; }
void *gpud_gpu_alloc(unsigned long size,uint64_t mask,unsigned int flags,struct gpud_gpu_account *account,void **va)
{
    *va=NULL;
    if (!size || flags&~(GPUD_GPU_ALLOC_CONTIGUOUS|GPUD_GPU_ALLOC_CACHED|GPUD_GPU_ALLOC_ALL_SPACES)) { errno=EINVAL; return NULL; }
    struct memory_charge *charge=NULL;
    if (account) {
        charge=calloc(1,sizeof(*charge));
        if (!charge) { errno=ENOMEM; return NULL; }
        charge->account=account; charge->bytes=charge_bytes(size);
        if (gpud_gpu_budget_charge(account,charge->bytes)) { free(charge); errno=ENOSPC; return NULL; }
    }
    unsigned int target=active_gpu_target();
    struct memory *m=allocate_device_buffer_owned(size,mask,target,NULL,NULL,
        (flags&GPUD_GPU_ALLOC_CACHED)!=0,!(flags&GPUD_GPU_ALLOC_CONTIGUOUS));
    if (!m) {
        int error=errno==ENOSPC?ENOSPC:ENOMEM;
        if (charge) { gpud_gpu_budget_uncharge(account,charge->bytes); free(charge); }
        errno=error; return NULL;
    }
    pthread_mutex_lock(&memory_lock);
    if (flags&GPUD_GPU_ALLOC_ALL_SPACES) m->gpu_exposed=m->reach_all=1;
    if (charge) { gpud_gpu_budget_get(account); charge->next=m->charges; m->charges=charge; m->gpu_exposed=1; }
    pthread_mutex_unlock(&memory_lock);
    *va=m->va;
    return m;
}
unsigned int gpud_memory_kernel_handle(void *memory) { return ((struct memory *)memory)->info.handle; }
int gpud_gpu_account_charge(struct gpud_gpu_account *account,void *handle)
{
    struct memory *m=handle;
    if (!account || !m) return -EINVAL;
    struct memory_charge *charge=calloc(1,sizeof(*charge));
    if (!charge) return -ENOMEM;
    pthread_mutex_lock(&memory_lock);
    int error=m->releasing || m->deferred?-EINVAL:0;
    for (struct memory_charge *c=m->charges;!error && c;c=c->next) if (c->account==account) error=1;
    if (!error) error=gpud_gpu_budget_charge(account,charge_bytes(m->length));
    if (!error) {
        gpud_gpu_budget_get(account);
        charge->account=account; charge->bytes=charge_bytes(m->length);
        charge->next=m->charges; m->charges=charge; m->gpu_exposed=1;
        charge=NULL;
    }
    pthread_mutex_unlock(&memory_lock);
    free(charge);
    return error>0?0:error;
}

static unsigned long long page_allocations;
void *gpud_platform_malloc_pages(unsigned long size)
{
    struct memory *m = allocate_software(size);
    if (m) __atomic_add_fetch(&page_allocations, 1, __ATOMIC_RELAXED);
    return m ? m->va : NULL;
}
void gpud_platform_free_pages(void *va, unsigned long size)
{
    (void)size;
    if (!va)
        return;
    pthread_mutex_lock(&memory_lock);
    struct memory_range *r=range_find(&virtual_index,(uintptr_t)va,1);
    struct memory *m=r?r->owner:NULL;
    pthread_mutex_unlock(&memory_lock);
    if (!m)
        gpud_platform_panic("pie-gpud: unknown process page allocation");
    __atomic_sub_fetch(&page_allocations, 1, __ATOMIC_RELAXED);
    release_memory(m);
}
uint64_t gpud_platform_kvtophys(const void *va)
{
    uint64_t result = 0;
    pthread_mutex_lock(&memory_lock);
    struct memory_range *r=range_find(&virtual_index,(uintptr_t)va,0);
    if (r) result=r->owner->address+((uintptr_t)va-r->start);
    pthread_mutex_unlock(&memory_lock);
    return result;
}
void *gpud_platform_dma_alloc(unsigned long size, uint64_t mask, void **va)
{
    struct memory *m = allocate_buffer(size, mask);
    *va = m ? m->va : NULL;
    return m;
}
void gpud_platform_memory_free(void *handle) { release_memory(handle); }
uint64_t gpud_platform_md_phys(void *md, uint64_t offset)
{
    struct memory *m = md;
    return m && offset < m->length ? m->address + offset : 0;
}
static int gpu_region(const struct memory *m)
{
    return m->kind==1 && (m->region.roles&kPIEGfxRoleGPU);
}
static int gpu_unmap_region(struct memory *m)
{
    if (!m->mapping_live) return 0;
    kern_return_t result=IOConnectUnmapMemory64(connection,kPIEGfxRegionBase+m->region.index,
        mach_task_self(),(mach_vm_address_t)m->mapping);
    if (result) {
        fprintf(stderr,"pie-gpud: GPU unmap region=%u result=%#x expected=0\n",m->region.index,result);
        return -EIO;
    }
    m->mapping=NULL; m->mapping_length=0; m->mapping_live=0;
    return 0;
}
static int gpu_map_region(struct memory *m)
{
    if (m->mapping_live || !(m->region.flags&kPIEGfxRegionMappable) || m->rpc_only) return 0;
    mach_vm_address_t address=0; mach_vm_size_t length=0;
    kern_return_t result=IOConnectMapMemory64(connection,kPIEGfxRegionBase+m->region.index,
        mach_task_self(),&address,&length,kIOMapAnywhere);
    if (result) {
        fprintf(stderr,"pie-gpud: GPU map region=%u result=%#x expected=0\n",m->region.index,result);
        return -EIO;
    }
    m->mapping=(void *)address; m->mapping_length=length; m->mapping_live=1;
    if (!address || length!=m->region.mappingLength) {
        fprintf(stderr,"pie-gpud: GPU map region=%u bytes=%llu expected=%llu\n",m->region.index,length,m->region.mappingLength);
        gpu_unmap_region(m);
        return -EIO;
    }
    return 0;
}
void *gpud_platform_map_phys(uint64_t address, unsigned long length, void **handle)
{
    *handle = NULL;
    void *result = NULL;
    pthread_rwlock_rdlock(&register_access);
    pthread_mutex_lock(&mapping_lock);
    pthread_mutex_lock(&memory_lock);
    struct memory *m=memory_at(address);
    if (m) {
        uint64_t offset = address - m->address;
        if (!(m->info.handle || m->kind == 1) || !length || offset >= m->length || length > m->length - offset)
            goto out;
        if (gpu_region(m)) {
            int later=!gpu_registers_live && active_gpu_target()==kPIEGfxTargetAdreno;
            if ((!gpu_registers_live && !later) || gpud_gpu_device_error()) goto out;
            if (!m->va) {
                void *va=mmap(NULL,(m->length+16383)&~16383ULL,PROT_NONE,MAP_PRIVATE|MAP_ANON,-1,0);
                if (va==MAP_FAILED) goto out;
                memory_va(m,va);
            }
            if (!later && gpu_map_region(m)) {
                if (!m->mapping_live && !m->maps) { munmap(m->va,(m->length+16383)&~16383ULL); memory_va(m,NULL); }
                goto out;
            }
        } else if (m->kind == 1 && !m->va) {
            pthread_mutex_unlock(&memory_lock);
            void *mapping = NULL;
            uint64_t mapping_length = 0;
            if ((m->region.flags & kPIEGfxRegionMappable) && !m->rpc_only) {
                mach_vm_address_t mapped = 0;
                mach_vm_size_t size = 0;
                kern_return_t error = IOConnectMapMemory64((m->region.roles&kPIEGfxRoleGPU)?connection:display_connection, kPIEGfxRegionBase + m->region.index,
                    mach_task_self(), &mapped, &size, kIOMapAnywhere);
                if (!error && size == m->region.mappingLength) {
                    mapping = (void *)mapped;
                    mapping_length = size;
                } else {
                    if (!error) IOConnectUnmapMemory64((m->region.roles&kPIEGfxRoleGPU)?connection:display_connection, kPIEGfxRegionBase + m->region.index, mach_task_self(), mapped);
                    fprintf(stderr, "pie-gpud: map region=%u result=%#x bytes=%llu expected=%llu\n",
                        m->region.index, error, size, m->region.mappingLength);
                }
            } else {
                mapping_length = (m->length + 16383) & ~16383ULL;
                mapping = mmap(NULL, mapping_length, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
                if (mapping == MAP_FAILED) mapping = NULL;
            }
            pthread_mutex_lock(&memory_lock);
            if (!mapping) goto out;
            m->mapping_live=1;
            m->mapping = mapping;
            m->mapping_length = mapping_length;
            memory_va(m,(char *)mapping + (((m->region.flags & kPIEGfxRegionMappable) && !m->rpc_only) ? m->region.mappingOffset : 0));
        }
        if (m->identity) {
            if (surface_cpu_begin(m)) goto out;
        } else {
            if (!m->va) goto out;
            m->maps++;
        }
        *handle = m;
        result = (char *)m->va + offset;
    }
out:
    pthread_mutex_unlock(&memory_lock);
    pthread_mutex_unlock(&mapping_lock);
    pthread_rwlock_unlock(&register_access);
    if (!result) fprintf(stderr, "pie-gpud: logical map failed address=%#llx size=%lu expected non-NULL\n", address, length);
    return result;
}
void gpud_platform_unmap_phys(void *handle)
{
    struct memory *m = handle;
    pthread_rwlock_wrlock(&register_access);
    pthread_mutex_lock(&mapping_lock);
    pthread_mutex_lock(&memory_lock);
    if (!m || !m->maps) {
        pthread_mutex_unlock(&memory_lock);
        fprintf(stderr, "pie-gpud: invalid logical unmap handle=%p maps=0 expected positive\n", handle);
        gpud_platform_panic("pie-gpud: invalid logical unmap");
    }
    if (m->identity) surface_cpu_end(m);
    else m->maps--;
    if (gpu_region(m) && !m->maps && m->va) {
        int error=gpu_unmap_region(m);
        if (!error && munmap(m->va,(m->length+16383)&~16383ULL)) error=-EIO;
        if (error) { m->maps++; __atomic_add_fetch(&memory_errors,1,__ATOMIC_RELAXED); }
        else memory_va(m,NULL);
    } else if (m->kind == 1 && !m->maps && m->mapping) {
        pthread_mutex_unlock(&memory_lock);
        int error;
        if ((m->region.flags & kPIEGfxRegionMappable) && !m->rpc_only && m->mapping_live)
            error = IOConnectUnmapMemory64((m->region.roles&kPIEGfxRoleGPU)?connection:display_connection, kPIEGfxRegionBase + m->region.index, mach_task_self(), (mach_vm_address_t)m->mapping);
        else
            error = munmap(m->mapping, m->mapping_length) ? errno : 0;
        pthread_mutex_lock(&memory_lock);
        if (error) {
            fprintf(stderr, "pie-gpud: unmap region=%u address=%p result=%#x expected=0; mapping retained\n",
                m->region.index, m->mapping, error);
            __atomic_add_fetch(&memory_errors, 1, __ATOMIC_RELAXED);
            m->maps++;
        } else {
            m->mapping=NULL; memory_va(m,NULL);
        }
    }
    pthread_mutex_unlock(&memory_lock);
    pthread_mutex_unlock(&mapping_lock);
    pthread_rwlock_unlock(&register_access);
}
int gpud_platform_dma_address(uint64_t address, uint64_t *bus)
{
    int found = 0;
    pthread_mutex_lock(&memory_lock);
    struct memory *m=memory_at(address);
    if (m && m->info.handle) {
        uint64_t offset=address-m->address;
        struct memory_range *r=&m->bus;
        if (m->bus_ranges) {
            unsigned int lo=0,hi=m->info.segmentCount;
            while (hi-lo>1) {
                unsigned int mid=lo+(hi-lo)/2;
                if (m->bus_ranges[mid].offset<=offset) lo=mid;
                else hi=mid;
            }
            r=&m->bus_ranges[lo];
        }
        *bus=r->start+(offset-r->offset);
        found=1;
    }
    pthread_mutex_unlock(&memory_lock);
    if (!found)
        fprintf(stderr, "pie-gpud: DMA of process pages unavailable\n");
    return found;
}
int gpud_platform_cpu_address(uint64_t bus, uint64_t *address)
{
    int found = 0;
    pthread_mutex_lock(&memory_lock);
    struct memory_range *r=range_find(&bus_index,bus,0);
    if (r) {
        *address=r->owner->address+r->offset+(bus-r->start);
        found=1;
    }
    pthread_mutex_unlock(&memory_lock);
    return found;
}
int gpud_gpu_validate_dma(unsigned long long address,unsigned long long bus,unsigned long long length)
{
    int valid=0;
    unsigned int handle=0,target=0,pending=0,kind=~0U;
    uint64_t owned=0,offset=0;
    struct gpud_gpu_span_failure failure={0,bus,length,~0ULL,0,0};
    pthread_mutex_lock(&memory_lock);
    struct memory *m=memory_at(address);
    if (m && m->info.handle) {
        handle=m->info.handle; target=m->info.target; owned=m->length; offset=address-m->address;
        kind=m->kind;
        pending=m->deferred || m->releasing;
        struct gpud_gpu_segment single={m->info.busAddress,m->length};
        const struct gpud_gpu_segment *segments=m->segments?m->segments:&single;
        valid=!pending && gpu_target(target) && (m->kind==0 || m->kind==3) &&
            gpud_gpu_address_fits(bus,length,gpud_gpu_dma_mask()) &&
            gpud_gpu_span_check_cursor(segments,m->segments?m->info.segmentCount:1,m->length,offset,bus,length,&failure,&m->dma_cursor);
        if (valid) m->gpu_exposed=1;
    }
    pthread_mutex_unlock(&memory_lock);
    if (!valid) {
        fprintf(stderr,"pie-gpud: GPU DMA check logical=%#llx bus=%#llx bytes=%llu handle=%u expected nonzero target=%u expected=%u kind=%u expected=0,3 owned_bytes=%llu offset=%llu pending=%u expected=0 result=0 expected=1\n",
            address,bus,length,handle,target,kPIEGfxTargetV3D,kind,(unsigned long long)owned,(unsigned long long)offset,pending);
        fprintf(stderr,"pie-gpud: GPU DMA comparison segment=%u offset=%llu bus=%#llx expected=%#llx bytes=%llu available=%llu expected aligned=4096 bus_limit=%#llx\n",
            failure.segment,failure.offset,failure.bus,failure.expected_bus,failure.length,failure.available,gpud_gpu_dma_mask()+1);
        __atomic_add_fetch(&memory_errors,1,__ATOMIC_RELAXED);
    }
    return valid?0:-EIO;
}
int gpud_platform_dma_reach(const char *path,uint64_t *reach)
{
    *reach=0;
    pthread_mutex_lock(&memory_lock);
    for (struct memory *m=*region_bucket(path);m;m=m->path_next) if (!strcmp(m->region.nodePath,path)) {
        PIEGfxTarget target;
        if (gpud_target((m->region.roles&kPIEGfxRoleGPU)?active_gpu_target():display_target(),&target))
            *reach=target.dmaAddressMask;
        break;
    }
    pthread_mutex_unlock(&memory_lock); return 0;
}
void gpud_platform_cache_flush_phys(uint64_t address,unsigned long length)
{
    if (gpud_platform_io_status()) return;
    if (!length) { __atomic_thread_fence(__ATOMIC_SEQ_CST); return; }
    int error=0;
    pthread_mutex_lock(&memory_lock);
    struct memory *m=memory_at(address);
    if (m && m->info.handle) {
        PIEGfxSyncBufferRequest request={m->info.handle,kPIEGfxSyncClean,address-m->address,length};
        if (length>m->length-request.offset || IOConnectCallStructMethod(gpud_connection_for_target(m->info.target),
            kPIEGfxSyncBuffer,&request,sizeof(request),NULL,NULL)) error=-EIO;
    }
    pthread_mutex_unlock(&memory_lock);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (error && !gpud_platform_io_fail(error)) {
        gpud_gpu_state_set(GPUD_GPU_FAILED,error); gpud_gpu_retirement_fail(error);
    }
}
void gpud_platform_counters(struct gpud_platform_counters *counters)
{
    memset(counters,0,sizeof(*counters));
    gpud_get_counts(&counters->counts);
    counters->memory_errors=gpud_memory_errors();
    counters->interrupt_errors=gpud_interrupt_errors();
    counters->scheduling_errors=gpud_scheduling_errors();
    gpud_interrupt_latency(&counters->interrupt_latency);
}
void gpud_get_counts(struct gpud_counts *counts)
{
    memset(counts, 0, sizeof(*counts));
    counts->threads = gpud_thread_count();
    counts->allocations = __atomic_load_n(&page_allocations, __ATOMIC_RELAXED);
    pthread_mutex_lock(&memory_lock);
    for (struct memory *m = memories; m; m = m->next) {
        counts->mappings += m->maps;
        if (m->kind == 2) {
            counts->console_buffers++;
            counts->console_bytes += m->length;
            continue;
        }
        if (m->kind == 1) continue;
        counts->buffers++;
        counts->handles += m->info.handle != 0;
    }
    pthread_mutex_unlock(&memory_lock);
}
static void native_memory_closed(int error)
{
    pthread_mutex_lock(&memory_lock);
    console_memory=NULL;
    struct memory_walk walk;
    walk_begin(&walk,0);
    while (walk.current) {
        struct memory *m=walk.current;
        walk.current=m->next;
        if (m->kind!=1 && m->info.handle && !gpu_target(m->info.target)) {
            m->native_retired=error?-1:1; m->retry_at=UINT64_MAX;
            if (!error && !m->maps && (m->deferred || m->kind==2)) forget_memory(m);
        }
    }
    walk_end(&walk);
    pthread_mutex_unlock(&memory_lock);
}
static kern_return_t release_display_again(kern_return_t result)
{
    unsigned int soc=role_infos[0].soc;
    if ((soc!=kPIEGfxSoCBCM2711 && soc!=kPIEGfxSoCBCM2712) || !native_shown) return result;
    for (unsigned int tries=1;tries<=3 && result==kIOReturnNotReady;tries++) {
        gpud_sleep_us(20000);
        io_service_t service=IOServiceGetMatchingService(kIOMainPortDefault,IOServiceMatching(kPIEGfxControllerClass));
        if (!service) return result;
        io_connect_t again=0;
        kern_return_t opened=IOServiceOpen(service,mach_task_self(),kPIEGfxDisplayClient,&again);
        IOObjectRelease(service);
        if (opened) {
            fprintf(stderr,"pie-gpud: console not restored; try %u open result=%#x\n",tries,opened);
            continue;
        }
        result=IOConnectCallScalarMethod(again,kPIEGfxReleaseDisplay,NULL,0,NULL,NULL);
        IOServiceClose(again);
        fprintf(stderr,"pie-gpud: console not restored; try %u ReleaseDisplay result=%#x\n",tries,result);
    }
    native_kept=result==kIOReturnNotReady;
    return result;
}
static int close_native_client(io_connect_t client)
{
    kern_return_t result=release_display_again(IOConnectCallScalarMethod(client,kPIEGfxReleaseDisplay,NULL,0,NULL,NULL));
    switch ((uint32_t)result) {
    case KERN_SUCCESS: native_release_error=0; break;
    case kIOReturnNoMemory: native_release_error=-ENOMEM; break;
    case kIOReturnBusy: native_release_error=-EBUSY; break;
    case kPIEBootFramebufferStale: native_release_error=-ESTALE; break;
    default: native_release_error=-EIO; break;
    }
    fprintf(stderr,"pie-gpud: ReleaseDisplay result=%#x recovery=%d\n",result,native_release_error);
    native_memory_closed(native_release_error);
    gpud_device_untrack(client);
    kern_return_t closed=IOServiceClose(client);
    if (closed) fprintf(stderr,"pie-gpud: display connection close result=%#x recovery=%d\n",closed,native_release_error);
    return native_release_error;
}
int gpud_native_display_result(void) { return native_release_error; }
int gpud_native_display_kept(void) { return native_kept; }
void gpud_native_display_shown(int shown) { native_shown=shown; }
static int retry_surface_unmaps(void)
{
    pthread_mutex_lock(&memory_lock);
    struct memory_walk walk;
    walk_begin(&walk,1);
    while (walk.current) {
        struct memory *m=walk.current;
        walk.current=m->pending_next;
        if (m->identity && !m->info.handle && !m->releasing && m->mapping_live) forget_memory(m);
    }
    walk_end(&walk);
    int pending=0;
    for (struct memory *m=memories;m;m=m->next)
        if (m->identity && m->mapping_live) { pending=1; break; }
    pthread_mutex_unlock(&memory_lock);
    return pending;
}
int gpud_disconnect(void)
{
    gpud_irq_stop(); gpud_region_counts(); gpud_regions_fini();
    int error=gpud_native_display_release();
    mali_spaces_set(0);
    if (connection && gpud_shutdown_adreno_powered())
        fprintf(stderr,"pie-gpud: the Adreno still has power at the end of the service; PIEGfx keeps it off until the system restarts\n");
    if (connection) { gpud_device_untrack(connection); IOServiceClose(connection); }
    gpud_bootfb_stop();
    if (surface_client && !retry_surface_unmaps()) { IOServiceClose(surface_client); surface_client=0; }
    connection=display_connection=0;
    adreno_set(&(PIEGfxTarget){0});
    memset(role_infos,0,sizeof(role_infos)); memset(&device_info,0,sizeof(device_info));
    return error;
}
static int withdraw_native_client(void)
{
    pthread_mutex_lock(&scanout_lock);
    io_connect_t client=display_connection;
    display_connection=0;
    pthread_mutex_unlock(&scanout_lock);
    return close_native_client(client);
}
int gpud_native_display_release(void)
{
    if (!display_connection) return native_release_error;
    gpud_irq_stop_role(GPUD_DEVICE_DISPLAY);
    int error=withdraw_native_client();
    gpud_display_extended_target(NULL);
    regions_abort_role(kPIEGfxRoleDisplay);
    memset(&role_infos[0],0,sizeof(role_infos[0])); merge_info();
    if (!error) error=gpud_bootfb_native_end();
    return error;
}

static void regions_abort_role(unsigned int roles)
{
    pthread_mutex_lock(&memory_lock);
    struct memory *m=regions;
    while (m) {
        struct memory *next=m->region_next;
        if (m->region.roles==roles) forget_memory(m);
        m=next;
    }
    pthread_mutex_unlock(&memory_lock);
}
static int regions_init_role(io_connect_t client,const PIEGfxInfo *info)
{
    unsigned int roles=client==connection?kPIEGfxRoleGPU:kPIEGfxRoleDisplay;
    unsigned char seen[256]={0};
    for (unsigned int i=0;i<info->regionCount;i++) {
        struct memory *m=calloc(1,sizeof(*m)); if (!m) return -1;
        uint64_t ordinal=i; size_t size=sizeof(m->region);
        kern_return_t error=IOConnectCallMethod(client,kPIEGfxGetRegion,&ordinal,1,NULL,0,NULL,NULL,&m->region,&size);
        PIEGfxRegion *region=&m->region;
        if (error || size!=sizeof(*region) || region->version!=kPIEGfxABIVersion || region->size!=size ||
            region->index>=256 || seen[region->index] || region->roles!=roles || !region->length || region->length>SIZE_MAX-16383 ||
            region->mappingOffset>region->mappingLength || region->length>region->mappingLength-region->mappingOffset ||
            !memchr(region->nodePath,0,sizeof(region->nodePath)) || !memchr(region->compatible,0,sizeof(region->compatible))) {
            free(m); return -1;
        }
        if (roles==kPIEGfxRoleGPU && info->soc==kPIEGfxSoCSM8250) adreno_check_node(region);
        seen[region->index]=1;
        m->kind=1; m->length=region->length;
        if (register_memory(m)) { free(m); return -1; }
    }
    return 0;
}
int gpud_regions_init(void) { return 0; }
int gpud_platform_mem_range(const char *path, int index, uint64_t *address, uint64_t *length)
{
    pthread_mutex_lock(&memory_lock);
    for (struct memory *m = *region_bucket(path); m; m = m->path_next)
        if (m->region.regIndex == (unsigned int)index && !strcmp(m->region.nodePath, path)) {
            *address = m->address;
            *length = m->length;
            pthread_mutex_unlock(&memory_lock);
            return 0;
        }
    pthread_mutex_unlock(&memory_lock);
    return -1;
}
void gpud_region_counts(void)
{
    for (struct memory *m = regions; m; m = m->region_next)
        if (m->kind == 1)
            fprintf(stderr, "pie-gpud: region=%u path=%s reg=%u physical=%#llx register_reads=%llu register_writes=%llu mode=%s\n",
                m->region.index, m->region.nodePath, m->region.regIndex, m->region.physicalBase,
                m->reads, m->writes, (m->region.flags & kPIEGfxRegionMappable) && !m->rpc_only ? "mapped" : "register calls");
}
void gpud_regions_fini(void)
{
    pthread_mutex_lock(&mapping_lock);
    pthread_mutex_lock(&memory_lock);
    struct memory *m = memories;
    while (m) {
        struct memory *next = m->next;
        if (m->kind == 1) {
            if (m->maps || m->mapping) gpud_platform_panic("pie-gpud: live MMIO mapping at disconnect");
            forget_memory(m);
        } else if (m->kind == 2) {
            forget_memory(m);
        }
        m = next;
    }
    console_memory = NULL;
    pthread_mutex_unlock(&memory_lock);
    pthread_mutex_unlock(&mapping_lock);
}
int gpud_gpu_mappings(unsigned int powered)
{
    int error=0;
    if (powered>1) return -EINVAL;
    if (powered && gpud_gpu_device_error()) return gpud_gpu_device_error();
    if (powered && gpud_device_error(GPUD_DEVICE_GPU)) return -EIO;
    pthread_rwlock_wrlock(&register_access);
    pthread_mutex_lock(&mapping_lock);
    pthread_mutex_lock(&memory_lock);
    gpu_registers_live=0;
    for (struct memory *m=regions;m;m=m->region_next) {
        if (!gpu_region(m) || !m->va) continue;
        int result=powered?gpu_map_region(m):gpu_unmap_region(m);
        if (result && !error) error=result;
        if (result && powered) break;
    }
    if (powered && error) for (struct memory *m=regions;m;m=m->region_next)
        if (gpu_region(m)) gpu_unmap_region(m);
    gpu_registers_live=powered && !error;
    pthread_mutex_unlock(&memory_lock); pthread_mutex_unlock(&mapping_lock);
    pthread_rwlock_unlock(&register_access); return error;
}
int gpud_gpu_interrupts_wait(void)
{
    if (gpud_gpu_active_target()!=kPIEGfxTargetAdreno) return 0;
    pthread_mutex_lock(&memory_lock);
    int wait=!gpu_registers_live;
    pthread_mutex_unlock(&memory_lock);
    return wait;
}
void gpud_gpu_registers_transition(int active)
{
    pthread_mutex_lock(&memory_lock);
    gpu_registers_transition=active;
    if (active) gpu_registers_owner=pthread_self();
    else pthread_cond_broadcast(&gpu_registers_settled);
    pthread_mutex_unlock(&memory_lock);
}
static struct memory *io_memory(const volatile void *address, size_t count)
{
    struct memory_range *r=range_find(&virtual_index,(uintptr_t)address,0);
    if (!r || r->owner->kind!=1) return NULL;
    if (count>r->length-((uintptr_t)address-r->start)) gpud_platform_panic("pie-gpud: MMIO access exceeds region");
    return r->owner;
}
struct io_access {
    uint64_t offset;
    unsigned int region;
    io_connect_t client;
    volatile void *address;
    int remote, programming, found, error, transition;
};
static struct io_access describe_io(const volatile void *address, size_t length, int writing)
{
    struct io_access access = {0};
    uint64_t start = gpud_platform_uptime_ns();
    pthread_mutex_lock(&memory_lock);
    struct memory *m = io_memory(address, length);
    if (m) {
        access.found = 1;
        access.error=gpud_device_error(m->region.roles&kPIEGfxRoleGPU?GPUD_DEVICE_GPU:GPUD_DEVICE_DISPLAY);
        access.region = m->region.index;
        access.client=(m->region.roles&kPIEGfxRoleGPU)?connection:display_connection;
        access.offset = (uintptr_t)address - (uintptr_t)m->va;
        access.remote = m->rpc_only || !(m->region.flags & kPIEGfxRegionMappable);
        access.address=(volatile void *)address;
        if (gpu_region(m)) {
            if (!access.error) access.error=gpud_gpu_device_error();
            if (!access.error) {
                if (!gpu_registers_live || (!access.remote && !m->mapping_live)) {
                    access.error=-EIO;
                    access.transition=gpu_registers_transition && !pthread_equal(gpu_registers_owner,pthread_self());
                }
                else if (!access.remote) access.address=(char *)m->mapping+m->region.mappingOffset+access.offset;
            }
        }
        if (access.remote) {
            if (writing) m->writes++;
            else m->reads++;
        }
        if (writing && strstr(m->region.compatible, "-hvs")) {
            uint64_t end = access.offset + length;
            access.programming = length && end > 0x4000;
            if (device_info.soc == kPIEGfxSoCBCM2711)
                access.programming |= access.offset < 0x2c && end > 0x20;
            else if (device_info.soc == kPIEGfxSoCBCM2712) {
                static const unsigned int heads[] = {0x3c, 0x5c, 0x7c, 0x110, 0x150, 0x190};
                for (unsigned int i = 0; i < sizeof(heads) / sizeof(heads[0]); i++)
                    access.programming |= access.offset < heads[i] + 4 && end > heads[i];
            }
        }
    }
    pthread_mutex_unlock(&memory_lock);
    io_timing.metadata_ns += gpud_platform_uptime_ns() - start;
    return access;
}
static int wait_registers(void)
{
    pthread_rwlock_unlock(&register_access);
    struct timespec until;
    clock_gettime(CLOCK_REALTIME,&until);
    unsigned long long ns=(unsigned long long)until.tv_nsec+GPU_REGISTER_WAIT_NS;
    until.tv_sec+=(time_t)(ns/1000000000ULL);
    until.tv_nsec=(long)(ns%1000000000ULL);
    pthread_mutex_lock(&memory_lock);
    int waited=0;
    while (gpu_registers_transition && waited!=ETIMEDOUT)
        waited=pthread_cond_timedwait(&gpu_registers_settled,&memory_lock,&until);
    int settled=!gpu_registers_transition;
    pthread_mutex_unlock(&memory_lock);
    pthread_rwlock_rdlock(&register_access);
    if (!settled) fprintf(stderr,"pie-gpud: register access waited wait_ns=%llu for a GPU power transition; access fails\n",GPU_REGISTER_WAIT_NS);
    return settled;
}
static struct io_access settled_io(const volatile void *address,size_t length,int writing)
{
    struct io_access access=describe_io(address,length,writing);
    while (access.transition && wait_registers()) access=describe_io(address,length,writing);
    return access;
}
uint64_t gpud_platform_io_read(const volatile void *address, unsigned int width)
{
    if (gpud_platform_io_status()) return ~(uint64_t)0;
    pthread_rwlock_rdlock(&register_access);
    struct io_access access = settled_io(address, width, 0);
    if (access.error) { gpud_platform_io_fail(access.error); pthread_rwlock_unlock(&register_access); return ~(uint64_t)0; }
    if (!access.found) {
        fprintf(stderr,"pie-gpud: checked register read address=%p width=%u registered=%d expected=1\n",address,width,access.found);
        gpud_platform_io_fail(-EIO);
        pthread_rwlock_unlock(&register_access); return ~(uint64_t)0;
    }
    uint64_t value = 0;
    if (access.remote) {
        if (width != 4 || access.offset % 4) {
            fprintf(stderr, "pie-gpud: register read width=%u expected=4 offset=%#llx expected aligned to 4\n", width, access.offset);
            if (gpud_platform_io_fail(-EINVAL)) { pthread_rwlock_unlock(&register_access); return ~(uint64_t)0; }
            gpud_platform_panic("pie-gpud: invalid register read");
        }
        PIEGfxReadRegistersRequest request = { access.region, 1, access.offset };
        PIEGfxRegisterValues values = {0};
        size_t n = sizeof(values);
        uint64_t start = gpud_platform_uptime_ns();
        kern_return_t error = IOConnectCallStructMethod(access.client, kPIEGfxReadRegisters, &request, sizeof(request), &values, &n);
        io_timing.read_rpc_ns += gpud_platform_uptime_ns() - start;
        if (error || n != sizeof(values) || values.version != device_info.version || values.size != n || values.count != 1) {
            fprintf(stderr, "pie-gpud: ReadRegisters region=%u offset=%#llx result=%#x expected=0 bytes=%zu expected=%zu version=%u expected=%u size=%u expected=%zu count=%u expected=1\n",
                access.region, access.offset, error, n, sizeof(values), values.version, device_info.version, values.size, n, values.count);
            gpud_phase("rpc.register.read.failed",access.region,error?error:-EIO);
            if (gpud_platform_io_fail(-EIO) || error==kIOReturnNotReady) { pthread_rwlock_unlock(&register_access); return ~(uint64_t)0; }
            gpud_platform_panic("pie-gpud: register read failed");
        }
        value = values.values[0];
    } else {
        address=access.address;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        switch (width) {
        case 1: value = *(const volatile uint8_t *)address; break;
        case 2: value = *(const volatile uint16_t *)address; break;
        case 4: value = *(const volatile uint32_t *)address; break;
        case 8: value = *(const volatile uint64_t *)address; break;
        default: abort();
        }
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
    pthread_rwlock_unlock(&register_access); return value;
}
static void lock_scanout_access(const struct io_access *access)
{
    if (!access->programming) return;
    uint64_t start = gpud_platform_uptime_ns();
    pthread_mutex_lock(&scanout_lock);
    io_timing.scanout_ns += gpud_platform_uptime_ns() - start;
}
void gpud_platform_io_write(uint64_t value, volatile void *address, unsigned int width)
{
    if (gpud_platform_io_status()) return;
    pthread_rwlock_rdlock(&register_access);
    struct io_access access = settled_io(address, width, 1);
    if (access.error) { gpud_platform_io_fail(access.error); pthread_rwlock_unlock(&register_access); return; }
    if (!access.found) {
        fprintf(stderr,"pie-gpud: checked register write address=%p width=%u value=%#llx registered=%d expected=1\n",address,width,value,access.found);
        gpud_platform_io_fail(-EIO);
        pthread_rwlock_unlock(&register_access); return;
    }
    lock_scanout_access(&access);
    if (access.remote) {
        if (width != 4 || access.offset % 4) {
            fprintf(stderr, "pie-gpud: register write width=%u expected=4 offset=%#llx expected aligned to 4\n", width, access.offset);
            if (gpud_platform_io_fail(-EINVAL)) goto finished;
            gpud_platform_panic("pie-gpud: invalid register write");
        }
        PIEGfxWriteRegistersRequest request = { .region = access.region, .count = 1,
            .registers = {{ .offset = access.offset, .value = (uint32_t)value }} };
        uint64_t start = gpud_platform_uptime_ns();
        kern_return_t error = IOConnectCallStructMethod(access.client, kPIEGfxWriteRegisters, &request, sizeof(request), NULL, NULL);
        io_timing.write_rpc_ns += gpud_platform_uptime_ns() - start;
        if (error) {
            fprintf(stderr, "pie-gpud: WriteRegisters region=%u offset=%#llx value=%#llx result=%#x expected=0\n", access.region, access.offset, value, error);
            gpud_phase("rpc.register.write.failed",access.offset,error);
            if (gpud_platform_io_fail(-EIO) || error==kIOReturnNotReady) goto finished;
            gpud_platform_panic("pie-gpud: register write failed");
        }
    } else {
        address=access.address;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        switch (width) {
        case 1: *(volatile uint8_t *)address = value; break;
        case 2: *(volatile uint16_t *)address = value; break;
        case 4: *(volatile uint32_t *)address = value; break;
        case 8: *(volatile uint64_t *)address = value; break;
        default: abort();
        }
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
finished:
    if (access.programming) pthread_mutex_unlock(&scanout_lock);
    pthread_rwlock_unlock(&register_access);
}
void gpud_platform_io_copy(void *to, const void *from, unsigned long count, int direction, int fill)
{
    if (gpud_platform_io_status()) return;
    pthread_rwlock_rdlock(&register_access);
    struct io_access access = settled_io(direction ? to : from, count, direction != 0);
    if (access.error) { gpud_platform_io_fail(access.error); pthread_rwlock_unlock(&register_access); return; }
    if (!access.found) { gpud_platform_io_fail(-EIO); pthread_rwlock_unlock(&register_access); return; }
    lock_scanout_access(&access);
    if (access.remote) {
        fprintf(stderr, "pie-gpud: bulk I/O region=%u offset=%#llx bytes=%lu mapped=0 expected=1\n", access.region, access.offset, count);
        gpud_platform_panic("pie-gpud: bulk I/O on registers-only region");
    }
    volatile uint8_t *destination = direction?access.address:to;
    const volatile uint8_t *source = direction?from:access.address;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    while (count) {
        const volatile void *io = direction ? (const volatile void *)destination : source;
        if (!((uintptr_t)io & 3) && count >= 4) {
            uint32_t value;
            if (direction == 2) value = 0x01010101U * (uint8_t)fill;
            else if (direction) memcpy(&value, (const void *)source, 4);
            else value = *(const volatile uint32_t *)source;
            if (direction) *(volatile uint32_t *)destination = value;
            else memcpy((void *)destination, &value, 4);
            destination += 4;
            if (source) source += 4;
            count -= 4;
        } else {
            *destination++ = direction == 2 ? (uint8_t)fill : *source++;
            count--;
        }
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (access.programming) pthread_mutex_unlock(&scanout_lock);
    pthread_rwlock_unlock(&register_access);
}

static int console_read(unsigned int region, uint64_t offset, unsigned int count, PIEGfxRegisterValues *values)
{
    PIEGfxReadRegistersRequest request = { region, count, offset };
    pthread_mutex_lock(&memory_lock);
    for (struct memory *m = regions; m; m = m->region_next)
        if (m->kind == 1 && m->region.index == region) { m->reads++; break; }
    pthread_mutex_unlock(&memory_lock);
    memset(values, 0, sizeof(*values));
    size_t size = sizeof(*values);
    kern_return_t error = IOConnectCallStructMethod(display_connection, kPIEGfxReadRegisters, &request, sizeof(request), values, &size);
    if (error || size != sizeof(*values) || values->version != device_info.version ||
        values->size != size || values->count != count) {
        fprintf(stderr, "pie-gpud: live console read region=%u offset=%#llx result=%#x expected=0 bytes=%zu expected=%zu version=%u expected=%u size=%u expected=%zu count=%u expected=%u\n",
            region, offset, error, size, sizeof(*values), values->version, device_info.version,
            values->size, sizeof(*values), values->count, count);
        if (error!=kIOReturnNotReady) __atomic_add_fetch(&memory_errors, 1, __ATOMIC_RELAXED);
        return -1;
    }
    return 0;
}
static int node_cpu_address(const char *path, uint64_t bus, uint64_t *cpu)
{
    struct gpud_dma_range ranges[8];
    unsigned int count = 0;
    io_registry_entry_t node = path[0] ? IORegistryEntryFromPath(kIOMainPortDefault, path) : MACH_PORT_NULL;
    if (!node) return 0;
    CFTypeRef property = IORegistryEntryCreateCFProperty(node, CFSTR("pieboot,dma-ranges"), kCFAllocatorDefault, 0);
    IOObjectRelease(node);
    if (property) {
        CFIndex length = CFGetTypeID(property) == CFDataGetTypeID() ? CFDataGetLength(property) : -1;
        int valid = length > 0 && length % (CFIndex)sizeof(ranges[0]) == 0 && (size_t)length <= sizeof(ranges);
        if (valid) {
            memcpy(ranges, CFDataGetBytePtr(property), (size_t)length);
            count = (unsigned int)(length / (CFIndex)sizeof(ranges[0]));
        }
        CFRelease(property);
        if (!valid) return 0;
    }
    return gpud_dma_cpu_address(ranges, count, bus, cpu);
}
static void trace_release_refusal(const PIEGfxMemoryInfo *info)
{
    PIEGfxRegion region = {0};
    char owner[kPIEGfxPathSize] = "";
    pthread_mutex_lock(&memory_lock);
    for (struct memory *m = regions; m; m = m->region_next) {
        if (m->kind != 1 || m->region.regIndex) continue;
        if (!region.length && strstr(m->region.compatible, "-hvs")) region = m->region;
        if (!owner[0] && gpu_target(info->target) &&
            strstr(m->region.compatible, info->target == kPIEGfxTargetMali ? "mali" : info->target == kPIEGfxTargetAdreno ? "adreno" : "v3d"))
            strlcpy(owner, m->region.nodePath, sizeof(owner));
    }
    if (!gpu_target(info->target)) strlcpy(owner, region.nodePath, sizeof(owner));
    pthread_mutex_unlock(&memory_lock);
    uint64_t object_cpu = 0, object_last = 0;
    int object_translated = info->length && info->busAddress <= UINT64_MAX - (info->length - 1) &&
        node_cpu_address(owner, info->busAddress, &object_cpu) &&
        node_cpu_address(owner, info->busAddress + info->length - 1, &object_last) &&
        object_last == object_cpu + info->length - 1;
    fprintf(stderr, "pie-gpud: release refusal handle=%u bus=%#llx cpu=%#llx translated=%d bytes=%llu observed_after_refusal=1 snapshot_references=not_reported_by_ABI\n",
        info->handle, info->busAddress, object_cpu, object_translated, info->length);
    if (device_info.soc != kPIEGfxSoCBCM2711 && device_info.soc != kPIEGfxSoCBCM2712) return;
    if (region.length <= kHVSListOffset) {
        fprintf(stderr, "pie-gpud: release refusal HVS bytes=%llu expected>%u\n", region.length, kHVSListOffset);
        return;
    }
    pthread_mutex_lock(&scanout_lock);
    if (!display_connection) goto done;
    bool gen6 = device_info.soc == kPIEGfxSoCBCM2712;
    uint32_t version = 0, list_words = kHVS5ListWords;
    PIEGfxRegisterValues values;
    if (gen6) {
        if (console_read(region.index, kHVS6Version, 2, &values)) goto done;
        version = values.values[0];
        list_words = values.values[1];
    }
    PIEGfxHVSLayout layout;
    if (!piegfxHVSGetLayout(gen6, version, &layout) || !list_words ||
        list_words > (region.length - kHVSListOffset) / sizeof(uint32_t)) {
        fprintf(stderr, "pie-gpud: release refusal invalid HVS layout gen6=%u version=%#x words=%u maximum=%llu\n",
            gen6, version, list_words, (region.length - kHVSListOffset) / sizeof(uint32_t));
        goto done;
    }
    for (unsigned int channel = 0; channel < kPIEGfxMaxConsoleChannels; channel++) {
        uint32_t offsets[] = { layout.controlBase + channel * layout.controlStride,
            layout.statusBase + channel * layout.statusStride,
            layout.activeBase + channel * layout.activeStride,
            layout.headBase + channel * layout.headStride };
        uint32_t state[4];
        for (unsigned int i = 0; i < 4; i++) {
            if (console_read(region.index, offsets[i], 1, &values)) goto done;
            state[i] = values.values[0];
        }
        bool idle = piegfxHVSIdleStatus(&layout, state[0], state[1]);
        uint32_t heads[] = { state[2] & layout.headMask, state[3] & layout.headMask };
        fprintf(stderr, "pie-gpud: release refusal HVS channel=%u control=%#x status=%#x idle=%u active=%u pending=%u\n",
            channel, state[0], state[1], idle, heads[0], heads[1]);
        if (idle) continue;
        for (unsigned int which = 0; which < 2; which++) {
            if (which && heads[0] == heads[1]) continue;
            uint32_t head = heads[which];
            if (head >= list_words) {
                fprintf(stderr, "pie-gpud: release refusal HVS channel=%u head=%u expected<%u\n", channel, head, list_words);
                continue;
            }
            unsigned int count = list_words - head;
            if (count > 32) count = 32;
            if (console_read(region.index, kHVSListOffset + (uint64_t)head * sizeof(uint32_t), count, &values)) goto done;
            PIEGfxHVSPlane plane = {0};
            bool decoded = piegfxHVSDecodeReference(values.values, count, gen6, version, &plane);
            uint64_t bytes = (uint64_t)plane.stride * plane.height, plane_cpu = 0, plane_last = 0;
            bool translated = decoded && object_translated && bytes && plane.address <= UINT64_MAX - (bytes - 1) &&
                node_cpu_address(region.nodePath, plane.address, &plane_cpu) &&
                node_cpu_address(region.nodePath, plane.address + bytes - 1, &plane_last) &&
                plane_last == plane_cpu + bytes - 1;
            bool overlap = translated && plane_cpu <= UINT64_MAX - bytes && object_cpu <= UINT64_MAX - info->length &&
                plane_cpu < object_cpu + info->length && object_cpu < plane_cpu + bytes;
            fprintf(stderr, "pie-gpud: release refusal HVS channel=%u head=%u prefix_words=%u control0=%#x decoded=%u bus=%#llx cpu=%#llx translated=%u bytes=%llu width=%u height=%u stride=%u overlap=%u prefix_only=1\n",
                channel, head, count, values.values[0], decoded, plane.address, plane_cpu, translated, bytes, plane.width, plane.height, plane.stride, overlap);
        }
    }
done:
    pthread_mutex_unlock(&scanout_lock);
}
int gpud_console_acquire_live(struct gpud_framebuffer *fb, unsigned long long *bus)
{
    PIEGfxRegion region = {0};
    pthread_mutex_lock(&memory_lock);
    for (struct memory *m = regions; m; m = m->region_next)
        if (m->kind == 1 && !m->region.regIndex && strstr(m->region.compatible, "-hvs")) {
            region = m->region;
            break;
        }
    pthread_mutex_unlock(&memory_lock);
    if (region.length <= kHVSListOffset) {
        fprintf(stderr, "pie-gpud: live console HVS region bytes=%llu required>%u\n", region.length, kHVSListOffset);
        return -1;
    }
    bool gen6 = device_info.soc == kPIEGfxSoCBCM2712;
    uint32_t version = 0, list_words = kHVS5ListWords;
    PIEGfxRegisterValues values;
    PIEGfxHVSLayout layout;
    PIEGfxHVSPlane candidates[kPIEGfxMaxConsoleChannels];
    unsigned int count = 0;
    int error = -1;
    pthread_mutex_lock(&scanout_lock);
    if (gen6) {
        if (console_read(region.index, kHVS6Version, 2, &values)) goto captured;
        version = values.values[0];
        list_words = values.values[1];
    }
    if (!piegfxHVSGetLayout(gen6, version, &layout) || !list_words ||
        list_words > (region.length - kHVSListOffset) / sizeof(uint32_t)) {
        fprintf(stderr, "pie-gpud: live console layout gen6=%u version=%#x words=%u capacity=%llu\n",
            gen6, version, list_words, (region.length - kHVSListOffset) / sizeof(uint32_t));
        goto captured;
    }
    for (unsigned int channel = 0; channel < kPIEGfxMaxConsoleChannels; channel++) {
        uint64_t control_offset = layout.controlBase + channel * layout.controlStride;
        uint64_t head_offset = layout.headBase + channel * layout.headStride;
        uint64_t active_offset = layout.activeBase + channel * layout.activeStride;
        if (console_read(region.index, control_offset, 1, &values)) goto captured;
        uint32_t control = values.values[0];
        if (!(control & kHVSChannelEnabled)) continue;
        if (console_read(region.index, head_offset, 1, &values)) goto captured;
        uint32_t head = values.values[0] & layout.headMask;
        if (console_read(region.index, active_offset, 1, &values)) goto captured;
        uint32_t active = values.values[0] & layout.headMask;
        if (head != active || head >= list_words) {
            fprintf(stderr, "pie-gpud: live console channel=%u head=%u active=%u expected equal and below %u\n", channel, head, active, list_words);
            continue;
        }
        uint32_t words[kPIEGfxMaxConsoleWords];
        unsigned int used = 0;
        bool ended = false;
        while (used < kPIEGfxMaxConsoleWords && used < list_words - head) {
            uint64_t offset = kHVSListOffset + ((uint64_t)head + used) * sizeof(uint32_t);
            if (console_read(region.index, offset, 1, &values)) goto captured;
            uint32_t word = values.values[0];
            words[used++] = word;
            if (word & kHVSListEnd) { ended = true; break; }
            unsigned int step = (word >> kHVSListStepShift) & kHVSListStepMask;
            if (!step || step - 1 > kPIEGfxMaxConsoleWords - used || step - 1 > list_words - head - used) break;
            if (step > 1) {
                if (console_read(region.index, offset + sizeof(uint32_t), step - 1, &values)) goto captured;
                memcpy(words + used, values.values, (step - 1) * sizeof(uint32_t));
                used += step - 1;
            }
        }
        PIEGfxHVSPlane plane = {0};
        bool decoded = ended && piegfxHVSDecodeReference(words, used, gen6, version, &plane);
        unsigned int first_size = used ? (words[0] >> kHVSListStepShift) & kHVSListStepMask : 0;
        if (!decoded || first_size + 1 != used ||
            plane.format != kPIEGfxConsoleXRGB8888 || plane.stride != (((uint64_t)plane.width * 4 + 63) & ~63ULL)) {
            fprintf(stderr, "pie-gpud: live console channel=%u head=%u words=%u expected=%u ended=%u decoded=%u expected=1,1 format=%u expected=32 width=%u height=%u stride=%u expected=%llu\n",
                channel, head, used, first_size + 1, ended, decoded, plane.format, plane.width, plane.height,
                plane.stride, ((uint64_t)plane.width * 4 + 63) & ~63ULL);
            continue;
        }
        if (console_read(region.index, control_offset, 1, &values)) goto captured;
        if (values.values[0] != control) {
            fprintf(stderr, "pie-gpud: live console channel=%u control=%#x expected=%#x\n", channel, values.values[0], control);
            continue;
        }
        if (console_read(region.index, head_offset, 1, &values)) goto captured;
        if ((values.values[0] & layout.headMask) != head) {
            fprintf(stderr, "pie-gpud: live console channel=%u head=%u expected=%u\n", channel, values.values[0] & layout.headMask, head);
            continue;
        }
        if (console_read(region.index, active_offset, 1, &values)) goto captured;
        if ((values.values[0] & layout.headMask) != active) {
            fprintf(stderr, "pie-gpud: live console channel=%u active=%u expected=%u\n", channel, values.values[0] & layout.headMask, active);
            continue;
        }
        candidates[count++] = plane;
    }
    error = count ? 0 : -1;
captured:
    pthread_mutex_unlock(&scanout_lock);
    if (error) {
        fprintf(stderr, "pie-gpud: live console candidates=%u expected positive capture_result=%d expected=0\n", count, error);
        return -1;
    }
    for (unsigned int i = 0; i < count; i++) {
        PIEGfxHVSPlane *plane = &candidates[i];
        int result = gpud_console_buffer(plane->width, plane->height, fb, bus);
        if (result == -EBUSY) continue;
        if (result) return result;
        fprintf(stderr, "pie-gpud: acquire live console %ux%u bus=%#llx expected=%#llx stride=%u expected=%u\n",
            fb->width, fb->height, *bus, plane->address, fb->stride, plane->stride);
        return *bus == plane->address && fb->stride == plane->stride ? 0 : -1;
    }
    fprintf(stderr, "pie-gpud: live console candidates=%u matched=0 expected positive\n", count);
    return -1;
}
int gpud_console_buffer(unsigned int width, unsigned int height, struct gpud_framebuffer *fb, unsigned long long *bus)
{
    struct memory *m;
    {
        m = calloc(1, sizeof(*m));
        if (!m) return -1;
        PIEGfxConsoleModeRequest request = { width, height, kPIEGfxConsoleXRGB8888, 0 };
        PIEGfxConsoleMode mode = {0};
        size_t n = sizeof(mode);
        pthread_mutex_lock(&scanout_lock);
        uint64_t start = gpud_platform_uptime_ns();
        kern_return_t error = IOConnectCallStructMethod(display_connection, kPIEGfxSetConsoleMode, &request, sizeof(request), &mode, &n);
        uint64_t elapsed = gpud_platform_uptime_ns() - start;
        pthread_mutex_unlock(&scanout_lock);
        fprintf(stderr, "pie-gpud: SetConsoleMode %ux%u result=%#x requested_bytes=%llu allocation_bytes=%llu handle=%u pool_capacity_bytes=%llu start_ns=%llu duration_ns=%llu\n",
            width, height, error, (((uint64_t)width * 4 + 63) & ~63ULL) * height,
            mode.memory.length, mode.memory.handle, display_pool_capacity, start, elapsed);
        if (error) {
            if (error == kIOReturnBusy)
                fprintf(stderr, "pie-gpud: SetConsoleMode retained the previous storage until scan-out retirement\n");
            else {
                struct gpud_display_memory memory;
                gpud_display_memory(&memory);
                fprintf(stderr, "pie-gpud: console allocation result=%#x expected=0 width=%u height=%u requested_bytes=%llu pool_capacity_bytes=%llu pool_stats=%u free_bytes=%llu largest_free_bytes=%llu buffer_bytes=%llu retained_console_bytes=%llu\n",
                    error, width, height, (((uint64_t)width * 4 + 63) & ~63ULL) * height,
                    memory.pool_capacity, memory.pool_stats, memory.pool_free, memory.largest_free,
                    memory.buffer_bytes, memory.console_bytes);
            }
            free(m);
            return error == kIOReturnBusy ? -EBUSY : error == kIOReturnNoMemory ? -ENOMEM : -EIO;
        }
        if (n != sizeof(mode) || mode.version != device_info.version || mode.size != n ||
            mode.width != width || mode.height != height || mode.format != kPIEGfxConsoleXRGB8888 ||
            mode.stride < (uint64_t)width * 4 || (mode.stride & 63) || !mode.memory.handle ||
            mode.memory.handle > UINT32_MAX - kPIEGfxBufferBase || mode.memory.version != device_info.version ||
            mode.memory.size != sizeof(mode.memory) || mode.memory.segmentCount != 1 ||
            mode.memory.flags != kPIEGfxMemoryContiguous || mode.memory.target != display_target() ||
            mode.memory.length < (uint64_t)mode.stride * height || (mode.memory.length & 16383) ||
            mode.memory.length > kPIEGfxClientMemoryLimit) {
            fprintf(stderr, "pie-gpud: console response bytes=%zu expected=%zu version=%u expected=%u size=%u expected=%zu width=%u expected=%u height=%u expected=%u format=%u expected=32 stride=%u minimum=%llu alignment=64 handle=%u range=1..%u memory_version=%u expected=%u memory_size=%u expected=%zu flags=%#x expected=%#x target=%u expected=%u segments=%u expected=1 length=%llu minimum=%llu maximum=%llu alignment=16384\n",
                n, sizeof(mode), mode.version, device_info.version, mode.size, n, mode.width, width, mode.height, height, mode.format,
                mode.stride, (uint64_t)width * 4, mode.memory.handle, UINT32_MAX - kPIEGfxBufferBase,
                mode.memory.version, device_info.version, mode.memory.size, sizeof(mode.memory), mode.memory.flags, kPIEGfxMemoryContiguous,
                mode.memory.target, display_target(), mode.memory.segmentCount, mode.memory.length,
                (uint64_t)mode.stride * height, kPIEGfxClientMemoryLimit);
            __atomic_add_fetch(&memory_errors, 1, __ATOMIC_RELAXED);
            free(m);
            return -EIO;
        }
        pthread_mutex_lock(&memory_lock);
        struct memory *existing = console_memory;
        int mapping_reused = existing && existing->info.handle == mode.memory.handle &&
            existing->info.length == mode.memory.length && existing->info.busAddress == mode.memory.busAddress &&
            existing->console_width == width && existing->console_height == height && existing->console_stride == mode.stride;
        if (mapping_reused) {
            free(m);
            m = existing;
        } else {
            if (existing) forget_memory(existing);
            console_memory = NULL;
        }
        pthread_mutex_unlock(&memory_lock);
        if (!mapping_reused) {
        m->info = mode.memory;
        m->length = mode.memory.length;
        m->kind = 2;
        m->console_width = width;
        m->console_height = height;
        m->console_stride = mode.stride;
        if (register_memory(m)) { free(m); return -1; }
        console_memory = m;
        }
        fprintf(stderr, "pie-gpud: console storage handle=%u mapping_reused=%u logical=%#llx bus=%#llx bytes=%llu\n",
            m->info.handle, mapping_reused, m->address, m->info.busAddress, m->length);
    }
    if (!m->va) {
        mach_vm_address_t address = 0;
        mach_vm_size_t size = 0;
        kern_return_t error = IOConnectMapMemory64(display_connection, kPIEGfxBufferBase + m->info.handle,
            mach_task_self(), &address, &size, kIOMapAnywhere);
        if (error || size != m->length || !address || (address & 16383)) {
            fprintf(stderr, "pie-gpud: console map handle=%u result=%#x address=%#llx bytes=%llu expected=%llu alignment=16384\n",
                m->info.handle, error, address, size, m->length);
            if (!error) IOConnectUnmapMemory64(display_connection, kPIEGfxBufferBase + m->info.handle, mach_task_self(), address);
            return -1;
        }
        pthread_mutex_lock(&memory_lock);
        memory_va(m,(void *)address);
        pthread_mutex_unlock(&memory_lock);
    }
    *fb = (struct gpud_framebuffer){ .address = m->address, .length = m->length,
        .width = width, .height = height, .stride = m->console_stride, .pixels = m->va };
    *bus = m->info.busAddress;
    return 0;
}

int gpud_console_shown(void)
{
    pthread_mutex_lock(&scanout_lock);
    PIEGfxConsoleSnapshotInfo snapshot = {0};
    size_t size = sizeof(snapshot);
    console_may_show = 1;
    kern_return_t error = IOConnectCallStructMethod(display_connection, kPIEGfxConsoleShown, NULL, 0, &snapshot, &size);
    fprintf(stderr, "pie-gpud: ConsoleShown result=%#x expected=0 channels=%u words=%u\n", error, snapshot.channelCount, snapshot.wordCount);
    pthread_mutex_unlock(&scanout_lock);
    if (error || size != sizeof(snapshot) || snapshot.version != device_info.version || snapshot.size != size ||
        !snapshot.channelCount || snapshot.channelCount > kPIEGfxMaxConsoleChannels || (!snapshot.wordCount && !gpud_target_available(kPIEGfxTargetVOP2))) {
        fprintf(stderr, "pie-gpud: snapshot bytes=%zu expected=%zu version=%u expected=%u size=%u channels=%u range=1..%u words=%u expected positive\n",
            size, sizeof(snapshot), snapshot.version, device_info.version, snapshot.size, snapshot.channelCount,
            kPIEGfxMaxConsoleChannels, snapshot.wordCount);
        return -1;
    }
    gpud_retire_buffers();
    return 0;
}
void gpud_console_present(int presenting) { console_presenting = presenting; }
void gpud_console_hidden(void)
{
    pthread_mutex_lock(&scanout_lock);
    if (console_presenting && !console_may_show) { pthread_mutex_unlock(&scanout_lock); return; }
    kern_return_t error = IOConnectCallStructMethod(display_connection, kPIEGfxConsoleHidden, NULL, 0, NULL, NULL);
    fprintf(stderr, "pie-gpud: ConsoleHidden result=%#x expected=0\n", error);
    if (!error) console_may_show = 0;
    if (error && error!=kIOReturnNotReady) __atomic_add_fetch(&memory_errors, 1, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&scanout_lock);
}
int gpud_console_canvas(unsigned int width, unsigned int height, unsigned int flags,
    struct gpud_framebuffer *fb, unsigned long long *bus)
{
    if (flags & ~GPUD_CONSOLE_LIVE) return -EINVAL;
    return flags ? gpud_console_acquire_live(fb, bus) : gpud_console_buffer(width, height, fb, bus);
}
int gpud_console_set_shown(int shown)
{
    if (shown) return gpud_console_shown();
    gpud_console_hidden();
    return 0;
}

int gpud_set_graphics(int graphics)
{
    uint64_t value = graphics != 0;
    kern_return_t error = IOConnectCallScalarMethod(display_connection, kPIEGfxSetGraphics, &value, 1, NULL, NULL);
    fprintf(stderr, "pie-gpud: SetGraphics value=%llu result=%#x expected=0\n", value, error);
    return error ? -EIO : 0;
}
static const IOSurfacePIEFormat *surface_format(uint32_t pixel_format)
{
    if (pixel_format == 0x41523234U) pixel_format = 0x42475241U;
    if (pixel_format == 0x52473136U) pixel_format = 0x4C353635U;
    return IOSurfacePIEFormatForPixelFormat(pixel_format);
}
int gpud_surface_ycbcr(unsigned int fourcc)
{
    const IOSurfacePIEFormat *f = IOSurfacePIEFormatForDRMFormat(fourcc);
    return f && f->subsampling != kIOSurfaceSubsamplingNone;
}
static int surface_plane(const IOSurfaceABIGeometry *g, const IOSurfacePIEFormat *f, unsigned int index,
    struct gpud_surface_layout *layout)
{
    const IOSurfacePIEPlaneFormat *p = &f->planes[index];
    const IOSurfaceABIPlane plane = f->planeCount ? g->planes[index] : (IOSurfaceABIPlane){ .offset = g->offset,
        .width = g->width, .height = g->height, .bytesPerRow = g->bytesPerRow, .bytesPerElement = g->bytesPerElement,
        .elementWidth = g->elementWidth, .elementHeight = g->elementHeight };
    uint64_t width = ((uint64_t)g->width + (1U << p->widthShift) - 1) >> p->widthShift;
    uint64_t height = ((uint64_t)g->height + (1U << p->heightShift) - 1) >> p->heightShift;
    uint64_t row = (width + p->elementWidth - 1) / p->elementWidth * p->bytesPerElement;
    uint64_t rows = (height + p->elementHeight - 1) / p->elementHeight;
    if (plane.width != width || plane.height != height || plane.bytesPerElement != p->bytesPerElement ||
        plane.elementWidth != p->elementWidth || plane.elementHeight != p->elementHeight ||
        plane.bytesPerRow < row || (!g->modifier && plane.bytesPerRow % 64) ||
        plane.offset % 4096 || (!index && plane.offset) || plane.offset > g->allocSize ||
        plane.bytesPerRow * rows > g->allocSize - plane.offset) return -EINVAL;
    layout->offsets[index] = plane.offset;
    layout->pitches[index] = plane.bytesPerRow;
    return 0;
}
int gpud_surface_describe(unsigned int port, struct gpud_surface *surface, struct gpud_surface_layout *layout)
{
    *surface = (struct gpud_surface){0};
    *layout = (struct gpud_surface_layout){0};
    IOSurfaceABIInfo info;
    int error=surface_hold(port,&info);
    if (error) return error;
    surface_drop(info.id);
    const IOSurfaceABIGeometry *g=&info.geometry;
    const IOSurfacePIEFormat *f=surface_format(g->pixelFormat);
    struct gpud_surface_layout found = { .modifier = g->modifier, .plane_count = f && f->planeCount ? f->planeCount : 1 };
    if (!f || g->planeCount != f->planeCount || !g->width || !g->height || g->width > 16384 || g->height > 16384 ||
        !g->allocSize || g->allocSize % 16384 || g->allocSize > kPIEGfxClientMemoryLimit) error = -EINVAL;
    for (unsigned int i = 0; !error && i < found.plane_count; i++) error = surface_plane(g, f, i, &found);
    if (error) {
        fprintf(stderr, "pie-gpud: rejected surface width=%u height=%u pitch=%u format=%#x planes=%u modifier=%#llx bytes=%llu expected a known format, its plane sizes, first plane at 0, plane offsets aligned=4096, linear pitches aligned=64, bytes at least each plane's end\n",
            g->width, g->height, g->planeCount ? g->planes[0].bytesPerRow : g->bytesPerRow, g->pixelFormat, g->planeCount,
            (unsigned long long)g->modifier, (unsigned long long)g->allocSize);
        return error;
    }
    *surface = (struct gpud_surface){ .length = g->allocSize, .width = g->width, .height = g->height,
        .pitch = found.pitches[0], .format = f->drmFormat, .identity = info.id };
    *layout = found;
    return 0;
}
int gpud_surface_lookup(unsigned int port, struct gpud_surface *surface)
{
    struct gpud_surface_layout layout;
    return gpud_surface_describe(port, surface, &layout);
}
int gpud_surface_layout(unsigned int port, struct gpud_surface_layout *layout)
{
    if (!gpud_display_surface_layout(port, layout)) return 0;
    struct gpud_surface surface;
    return gpud_surface_describe(port, &surface, layout);
}
int gpud_surface_pin(unsigned int port, struct gpud_surface *surface)
{
    int error = gpud_surface_lookup(port, surface);
    if (error) return error;
    struct memory *m = calloc(1, sizeof(*m));
    if (!m) return -ENOMEM;
    m->kind = 3;
    PIEGfxImportSurfaceRequest request = { .identifier = port, .source = kPIEGfxSurfacePort,
        .target = display_target() };
    size_t size = sizeof(m->info);
    kern_return_t result = IOConnectCallStructMethod(display_connection, kPIEGfxImportSurface, &request, sizeof(request), &m->info, &size);
    if (result) {
        fprintf(stderr, "pie-gpud: ImportSurface result=%#x expected=0 id=%u width=%u height=%u pitch=%u bytes=%llu\n",
            result, surface->identity, surface->width, surface->height, surface->pitch, surface->length);
        free(m);
        return result == kIOReturnNoMemory ? -ENOMEM : result == kIOReturnNoSpace ? -ENOSPC : -EINVAL;
    }
    m->length = m->info.length;
    int registered = register_memory(m) == 0;
    if (!registered) {
        pthread_mutex_lock(&memory_lock);
        memory_link(m);
        pthread_mutex_unlock(&memory_lock);
    }
    if (!registered || size != sizeof(m->info) || m->info.version != device_info.version || m->info.size != sizeof(m->info) ||
        !m->info.handle || m->info.target != display_target() || m->length != surface->length ||
        !(m->info.flags & kPIEGfxMemoryContiguous) || m->info.segmentCount != 1 || !m->info.busAddress) {
        fprintf(stderr, "pie-gpud: surface import rejected result=%#x bytes=%zu expected=%zu handle=%u flags=%#x required=%#x segments=%u expected=1 length=%llu expected=%llu\n",
            result, size, sizeof(m->info), m->info.handle, m->info.flags, kPIEGfxMemoryContiguous,
            m->info.segmentCount, m->length, surface->length);
        fprintf(stderr, "pie-gpud: scanout refused: a physically contiguous IOSurface is required\n");
        release_memory(m);
        return -EINVAL;
    }
    PIEGfxGetSegmentsRequest segments_request = { .handle = m->info.handle, .count = 1 };
    PIEGfxSegments segments = {0};
    size = sizeof(segments);
    result = IOConnectCallStructMethod(display_connection, kPIEGfxGetSegments, &segments_request, sizeof(segments_request), &segments, &size);
    if (result || size != sizeof(segments) || segments.version != device_info.version || segments.size != sizeof(segments) ||
        segments.handle != m->info.handle || segments.first || segments.count != 1 || segments.totalCount != 1 ||
        segments.segments[0].busAddress != m->info.busAddress || segments.segments[0].length != m->length ||
        segments.dmaAddressMask || segments.physicalAddressBits || segments.flags) {
        fprintf(stderr, "pie-gpud: surface segments result=%#x bytes=%zu expected=%zu count=%u total=%u expected=1,1 bus=%#llx expected=%#llx bytes=%llu expected=%llu\n",
            result, size, sizeof(segments), segments.count, segments.totalCount, segments.segments[0].busAddress,
            m->info.busAddress, segments.segments[0].length, m->length);
        release_memory(m);
        return -EINVAL;
    }
    surface->bus = m->info.busAddress;
    surface->handle = m;
    fprintf(stderr, "pie-gpud: surface pinned id=%u handle=%u bytes=%llu bus=%#llx\n",
        surface->identity, m->info.handle, m->length, surface->bus);
    return 0;
}
void gpud_surface_release(void *handle)
{
    release_memory(handle);
}
unsigned int gpud_surface_kernel_handle(void *handle)
{
    const struct memory *m = handle;
    return m ? m->info.handle : 0;
}

static int gpu_segments(struct memory *m)
{
    unsigned int total = m->info.segmentCount;
    if (!total || total > m->length / 4096) return -EINVAL;
    m->segments = calloc(total, sizeof(*m->segments));
    if (!m->segments) return -ENOMEM;
    uint64_t covered = 0;
    for (unsigned int first = 0; first < total;) {
        unsigned int requested = total - first;
        if (requested > kPIEGfxMaxSegmentsPerCall) requested = kPIEGfxMaxSegmentsPerCall;
        PIEGfxGetSegmentsRequest request = { .handle = m->info.handle, .first = first, .count = requested };
        PIEGfxSegments reply = {0};
        size_t size = sizeof(reply);
        kern_return_t error = IOConnectCallStructMethod(gpud_connection_for_target(m->info.target), kPIEGfxGetSegments,
            &request, sizeof(request), &reply, &size);
        if (error || size != sizeof(reply) || reply.version != device_info.version || reply.size != size ||
            reply.handle != m->info.handle || reply.first != first || reply.totalCount != total ||
            !reply.count || reply.count > requested) {
            fprintf(stderr, "pie-gpud: GPU segments result=%#x expected=0 size=%zu expected=%zu version=%u expected=%u handle=%u expected=%u first=%u expected=%u count=%u maximum=%u total=%u expected=%u\n",
                error, size, sizeof(reply), reply.version, device_info.version, reply.handle, m->info.handle,
                reply.first, first, reply.count, requested, reply.totalCount, total);
            return -EIO;
        }
        for (unsigned int i = 0; i < reply.count; i++) {
            uint64_t bus = reply.segments[i].busAddress, length = reply.segments[i].length;
            if (!gpud_gpu_address_fits(bus,length,gpud_gpu_dma_mask())) {
                fprintf(stderr,"pie-gpud: GPU import rejected segment=%u bus=%#llx bytes=%llu mask=%#llx result=%d expected=0\n",
                    first+i,bus,length,gpud_gpu_dma_mask(),-ERANGE);
                return -ERANGE;
            }
            if (!length || (bus & 4095) || (length & 4095) || covered > m->length || length > m->length - covered ||
                bus >= (1ULL << 36) || length > (1ULL << 36) - bus) {
                fprintf(stderr, "pie-gpud: GPU segment=%u bus=%#llx bytes=%llu covered=%llu total=%llu expected aligned=4096, bounded, bus below=0x1000000000\n",
                    first + i, bus, length, covered, m->length);
                return -EINVAL;
            }
            m->segments[first + i] = (struct gpud_gpu_segment){ bus, length };
            covered += length;
        }
        first += reply.count;
    }
    if (covered != m->length) {
        fprintf(stderr, "pie-gpud: GPU segment coverage=%llu expected=%llu\n", covered, m->length);
        return -EINVAL;
    }
    return 0;
}
static int gpu_import_error(int result)
{
    if (result==kIOReturnNoResources) return -ENOSPC;
    return result==kIOReturnNoMemory ? -ENOMEM : -EINVAL;
}
static uint64_t driver_limit=kPIEGfxClientMemoryLimit;
int gpud_gpu_memory_import_dma(unsigned int port, struct gpud_gpu_memory *memory)
{
    *memory = (struct gpud_gpu_memory){0};
    IOSurfaceABIInfo info;
    int lookup=surface_hold(port,&info);
    if (lookup) return lookup;
    uint64_t length=info.geometry.allocSize;
    if (!length || length>kPIEGfxClientMemoryLimit || (length&16383) || info.geometry.offset) {
        surface_drop(info.id);
        return -EINVAL;
    }
    struct memory *m = calloc(1, sizeof(*m));
    if (!m) { surface_drop(info.id); return -ENOMEM; }
    if (gpud_gpu_device_charge(length)) { surface_drop(info.id); free(m); return -ENOSPC; }
    m->accounted=length;
    m->gpu_exposed=private_tables(active_gpu_target());
    m->kind = 3;
    m->identity=info.id;
    m->surface_pool=!!(info.flags&kIOSurfaceABIInfoDisplayPool);
    PIEGfxImportSurfaceRequest request = { .identifier = port, .source = kPIEGfxSurfacePort, .target = active_gpu_target() };
    size_t size = sizeof(m->info);
    kern_return_t result = IOConnectCallStructMethod(connection, kPIEGfxImportSurface, &request, sizeof(request), &m->info, &size);
    if (result) {
        unsigned long long buffers=0,imports=0,bytes=0;
        gpud_gpu_memory_counts(&buffers,&imports,&bytes);
        fprintf(stderr, "pie-gpud: GPU ImportSurface result=%#x expected=0 errno=%d expected=0 requested_bytes=%llu tracked_GPU_buffers=%llu tracked_GPU_imports=%llu tracked_GPU_bytes=%llu kernel_client_object_limit=%u kernel_client_byte_limit=%llu\n",
            result,-gpu_import_error(result),length,buffers,imports,bytes,kPIEGfxMaxMemoryObjects,driver_limit);
        gpud_gpu_device_uncharge(m->accounted); surface_drop(info.id); free(m);
        return gpu_import_error(result);
    }
    m->length = m->info.length;
    int error=0;
    if (size != sizeof(m->info) || m->info.size != size || m->info.version != device_info.version ||
        !m->info.handle || m->info.target != active_gpu_target() || m->length != length ||
        (m->info.flags & ~kPIEGfxMemoryContiguous)) {
        fprintf(stderr, "pie-gpud: GPU import metadata size=%zu expected=%zu version=%u expected=%u handle=%u target=%u expected=%u bytes=%llu expected=%llu flags=%#x allowed=%#x\n",
            size, sizeof(m->info), m->info.version, device_info.version, m->info.handle, m->info.target,
            kPIEGfxTargetV3D, m->length, length, m->info.flags, kPIEGfxMemoryContiguous);
        error=-EINVAL;
    } else error=gpu_segments(m);
    if (error || register_memory(m)) {
        pthread_mutex_lock(&memory_lock);
        memory_link(m);
        release_memory_locked(m);
        pthread_mutex_unlock(&memory_lock);
        return error?error:-ENOMEM;
    }
    *memory = (struct gpud_gpu_memory){ .handle = m, .address = m->address,
        .length = length, .count = m->info.segmentCount, .identity = info.id, .segments = m->segments };
    __asm__ volatile("dsb sy" ::: "memory");
    return 0;
}
int gpud_gpu_memory_import(unsigned int port,struct gpud_gpu_memory *memory)
{
    int error=gpud_gpu_memory_import_dma(port,memory);
    if (error) return error;
    struct memory *m=memory->handle;
    pthread_mutex_lock(&memory_lock);
    error=surface_map(m);
    if (!error) {
        m->keep_va=1;
        memory->pixels=m->va;
    }
    pthread_mutex_unlock(&memory_lock);
    if (error) {
        release_memory(m);
        *memory=(struct gpud_gpu_memory){0};
    }
    return error;
}
void gpud_gpu_surface_info(struct gpud_gpu_surface_ref *surface)
{
    IOSurfaceABIInfo info;
    if (surface_hold(surface->port,&info)) return;
    surface->identity=info.id;
    surface->size=info.geometry.allocSize;
    surface_drop(info.id);
}
int gpud_gpu_memory_on_retire(void *handle,void (*callback)(void *),void *context)
{
    struct memory *m=handle;
    pthread_mutex_lock(&memory_lock);
    int error=!m || m->retired || m->releasing || m->deferred?-EINVAL:0;
    if (!error) { m->retired=callback; m->retired_context=context; m->retired_owner=gpud_thread_owner(); m->gpu_exposed=1; }
    pthread_mutex_unlock(&memory_lock); return error;
}
int gpud_gpu_memory_cpu_map(void *handle,void **pixels)
{
    if (!pixels) return -EINVAL;
    struct memory *m=handle;
    pthread_mutex_lock(&memory_lock);
    int error=surface_cpu_begin(m);
    *pixels=error?NULL:m->va;
    pthread_mutex_unlock(&memory_lock);
    return error;
}
int gpud_gpu_memory_cpu_begin(void *handle)
{
    void *pixels;
    return gpud_gpu_memory_cpu_map(handle,&pixels);
}
void gpud_gpu_memory_cpu_end(void *handle)
{
    pthread_mutex_lock(&memory_lock);
    surface_cpu_end(handle);
    pthread_mutex_unlock(&memory_lock);
}
void gpud_gpu_memory_counts(unsigned long long *buffers, unsigned long long *imports, unsigned long long *bytes)
{
    *buffers = *imports = *bytes = 0;
    pthread_mutex_lock(&memory_lock);
    for (struct memory *m = memories; m; m = m->next) {
        if (!m->info.handle || !gpu_target(m->info.target) || (m->kind != 0 && m->kind != 3)) continue;
        if (m->kind == 3) (*imports)++; else (*buffers)++;
        *bytes += m->length;
    }
    pthread_mutex_unlock(&memory_lock);
}

static int driver_limit_call(uint64_t limit,uint64_t *largest)
{
    uint64_t reply[3]={0};
    uint32_t count=3;
    kern_return_t result=IOConnectCallScalarMethod(connection,kPIEGfxMemoryLimit,&limit,1,reply,&count);
    if (!limit && result==kIOReturnUnsupported) {
        fprintf(stderr,"pie-gpud: PIEGfx MemoryLimit unsupported\n");
        return -ENOTSUP;
    }
    int error=result || count!=3 || !reply[0] || reply[1]<reply[0] || (limit && reply[0]!=limit)?-EIO:0;
    if (!error) { driver_limit=reply[0]; if (largest) *largest=reply[1]; }
    fprintf(stderr,"pie-gpud: PIEGfx memory limit request=%llu result=%#x limit=%llu largest=%llu held=%llu\n",
        limit,result,reply[0],reply[1],reply[2]);
    return error;
}
static int driver_limit_adjustable;
int gpud_gpu_limit_set(unsigned long long total)
{
    if (!driver_limit_adjustable || total==driver_limit) return 0;
    if (!driver_limit_call(total,NULL)) return 0;
    if (driver_limit_call(0,NULL)) driver_limit=0;
    return -EIO;
}
static uint64_t surface_client_limit(uint64_t ram)
{
    uint64_t limit=0;
    io_service_t service=IOServiceGetMatchingService(kIOMainPortDefault,IOServiceMatching("IOSurfaceRoot"));
    CFTypeRef value=service?IORegistryEntryCreateCFProperty(service,CFSTR("IOSurfaceLimitClient"),kCFAllocatorDefault,0):NULL;
    if (service) IOObjectRelease(service);
    if (value && CFGetTypeID(value)==CFNumberGetTypeID()) CFNumberGetValue(value,kCFNumberSInt64Type,&limit);
    if (value) CFRelease(value);
    return limit?limit:ram/4;
}
int gpud_gpu_limits_start(void)
{
    uint64_t ram=0,largest=~0ULL; size_t bytes=sizeof(ram);
    if (sysctlbyname("hw.memsize",&ram,&bytes,NULL,0) || bytes!=sizeof(ram) || !ram) return -EIO;
    struct gpud_display_memory display_stats; gpud_display_memory(&display_stats);
    int probe=driver_limit_call(0,&largest);
    driver_limit_adjustable=!probe;
    int error=gpud_gpu_account_init(ram,display_stats.pool_capacity,largest,kPIEGfxMaxMemoryObjects,"/etc/pie/gpud.conf");
    if (error) return error;
    gpud_gpu_account_surfaces(surface_client_limit(ram),
        kIOSurfaceABIMaxAllocSize<kPIEGfxClientMemoryLimit?kIOSurfaceABIMaxAllocSize:kPIEGfxClientMemoryLimit);
    struct gpud_settings settings;
    gpud_settings_get(&settings);
    gpud_gpu_account_configure(settings.gpu_memory);
    struct gpud_gpu_memory_state memory;
    gpud_gpu_account_memory(&memory);
    if ((probe && probe!=-ENOTSUP) || gpud_gpu_limit_set(memory.values[GPUD_GPU_MEMORY_TOTAL].active_bytes)) {
        fprintf(stderr,"pie-gpud: GPU memory %s, limiting total to %llu bytes\n",
            probe?"limit read from PIEGfx failed":"total refused by PIEGfx",kPIEGfxClientMemoryLimit);
        gpud_gpu_account_ceiling(kPIEGfxClientMemoryLimit);
        gpud_gpu_account_memory(&memory);
    }
    for (unsigned int i=0;i<GPUD_GPU_MEMORY_ITEMS;i++) {
        const struct gpud_gpu_memory_value *v=&memory.values[i];
        fprintf(stderr,"pie-gpud: GPU memory %s saved=%llu active=%llu range=%llu..%llu%s\n",gpud_settings_memory_name(i),
            v->saved_bytes,v->active_bytes,v->minimum_bytes,v->maximum_bytes,
            v->flags&GPUD_GPU_MEMORY_REFUSED?"; saved value not possible on this device, using auto":"");
    }
    return 0;
}
