/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include <IOKit/IOKitLib.h>
#include <IOKit/pwr_mgt/IOPMLibDefs.h>
#include <IOKit/IOMessage.h>
#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "gpud_darwin.h"
#include "gpud_rkvop.h"
#include "gpud_rkvop_regs.h"
#include "gpud_hud.h"
#include "gpud_loop.h"
#include "gpud_platform_private.h"
#define RKVOP_CACHE 2U
#define RKVOP_WAKE_TIMER 4U
#define RKVOP_WAKE_RETRY_NS 16000000ULL
#define RKVOP_WAKE_SLOW_NS 250000000ULL
#define RKVOP_WAKE_FAST_FOR_NS 500000000ULL
#define RKVOP_WAKE_REPORT_NS 1000000000ULL
#define RKVOP_CONFIRM_WRITES 2U
#define RKVOP_CONSOLE_ATTEMPTS 4U
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct pie_vop2_io io;
static struct gpud_display_mode mode;
static uint64_t pixel_clock_hz;
static struct gpud_surface cache[RKVOP_CACHE];
static struct gpud_rkvop_image current[2], queued[2];
static struct gpud_rkvop_plan plan;
static struct gpud_display_update completed;
static void *irq;
static mach_vm_address_t mapping;
static uint32_t memory_type;
static uint64_t sequence, timestamp, last_vblank, cookie, generation = 1;
static uint64_t vblank_targets[3];
#define RKVOP_FS_LINGER 8U
static unsigned int fs_enabled, fs_idle;
static unsigned int selecting, selected, owned, vblank, pending, submitted, notify_commit, wake_pending, sleeping, closing;
static unsigned int acquired, wake_acquired, wake_console, console_attempts;
static uint64_t standby_since, wake_count, console_retry_at;
static unsigned int standby_reported, confirm, confirm_tries, confirm_late;
static uint64_t confirm_at, confirm_since, confirm_next;
static pthread_t power_thread;
static IONotificationPortRef power_port;
static io_connect_t power_connection;
static io_object_t power_notifier;
static unsigned int power_stopping, power_started;
static uint32_t read_register(void *context, uint32_t offset)
{
    if (gpud_device_error(GPUD_DEVICE_DISPLAY)) return UINT32_MAX;
    __asm__ volatile("dsb sy" ::: "memory");
    uint32_t value = ((const volatile uint32_t *)context)[offset / 4];
    __asm__ volatile("dsb sy" ::: "memory");
    return value;
}
static void write_register(void *context, uint32_t offset, uint32_t value)
{
    if (gpud_device_error(GPUD_DEVICE_DISPLAY)) return;
    __asm__ volatile("dsb sy" ::: "memory");
    ((volatile uint32_t *)context)[offset / 4] = value;
    __asm__ volatile("dsb sy" ::: "memory");
}
static uint64_t monotonic_ns(void)
{
    return gpud_loop_now();
}
static uint64_t vblank_due(void)
{
    uint64_t due=0;
    for (unsigned int i=0;i<3;i++) if (vblank_targets[i] && (!due || vblank_targets[i]<due)) due=vblank_targets[i];
    return due;
}
static uint64_t frame_ns(void)
{
    if (pixel_clock_hz) return (uint64_t)mode.htotal*mode.vtotal*1000000000ULL/pixel_clock_hz;
    return mode.clock?(uint64_t)mode.htotal*mode.vtotal*1000000ULL/mode.clock:0;
}
static void catch_up(uint64_t now)
{
    uint64_t period=frame_ns();
    if (fs_enabled || !period || !timestamp || now<=timestamp) return;
    uint64_t frames=(now-timestamp)/period;
    sequence+=frames; timestamp+=frames*period;
}
static void fs_want(uint64_t now)
{
    if (fs_enabled || sleeping || wake_pending || !selected) return;
    catch_up(now);
    io.write(io.context, PIE_VOP2_INTR_CLR1, 0x00010001U);
    io.write(io.context, PIE_VOP2_INTR_EN1, 0x00010001U);
    fs_enabled=1; fs_idle=0;
}
static int irq_stats;
static uint64_t irq_calls, irq_empty, irq_frames, irq_other, irq_ignored, irq_wakes, irq_presented, irq_bits[10];
static void irq_report(unsigned long long elapsed)
{
    uint64_t calls = __atomic_exchange_n(&irq_calls, 0, __ATOMIC_RELAXED);
    uint64_t empty = __atomic_exchange_n(&irq_empty, 0, __ATOMIC_RELAXED);
    uint64_t frames = __atomic_exchange_n(&irq_frames, 0, __ATOMIC_RELAXED);
    uint64_t other = __atomic_exchange_n(&irq_other, 0, __ATOMIC_RELAXED);
    uint64_t ignored = __atomic_exchange_n(&irq_ignored, 0, __ATOMIC_RELAXED);
    uint64_t wakes = __atomic_exchange_n(&irq_wakes, 0, __ATOMIC_RELAXED);
    uint64_t presented = __atomic_exchange_n(&irq_presented, 0, __ATOMIC_RELAXED);
    unsigned long long bits[10];
    for (unsigned int i = 0; i < 10; i++) bits[i] = __atomic_exchange_n(&irq_bits[i], 0, __ATOMIC_RELAXED);
    if (!calls) return;
    fprintf(stderr, "pie-gpud: rkvop irq calls_hz=%.2f frame_start_hz=%.2f other_hz=%.2f empty_hz=%.2f ignored_hz=%.2f wake_hz=%.2f presented_hz=%.2f bit2=%llu bit3=%llu bit4=%llu bit5=%llu bit6=%llu bit7=%llu bit9=%llu\n",
        calls * 1e9 / elapsed, frames * 1e9 / elapsed, other * 1e9 / elapsed, empty * 1e9 / elapsed,
        ignored * 1e9 / elapsed, wakes * 1e9 / elapsed, presented * 1e9 / elapsed,
        bits[2], bits[3], bits[4], bits[5], bits[6], bits[7], bits[9]);
}
static void irq_record(uint32_t status, unsigned int outcome)
{
    if (!__atomic_load_n(&irq_stats, __ATOMIC_RELAXED)) return;
    __atomic_add_fetch(&irq_calls, 1, __ATOMIC_RELAXED);
    if (outcome & RKVOP_IRQ_IGNORED) __atomic_add_fetch(&irq_ignored, 1, __ATOMIC_RELAXED);
    else if (!status) __atomic_add_fetch(&irq_empty, 1, __ATOMIC_RELAXED);
    if (status & PIE_VOP2_FS) __atomic_add_fetch(&irq_frames, 1, __ATOMIC_RELAXED);
    if (status & ~PIE_VOP2_FS) __atomic_add_fetch(&irq_other, 1, __ATOMIC_RELAXED);
    for (unsigned int i = 0; i < 10; i++) if (status & (1U << i)) __atomic_add_fetch(&irq_bits[i], 1, __ATOMIC_RELAXED);
    if (outcome & RKVOP_IRQ_WAKE) __atomic_add_fetch(&irq_wakes, 1, __ATOMIC_RELAXED);
    if (outcome & RKVOP_IRQ_PRESENTED) __atomic_add_fetch(&irq_presented, 1, __ATOMIC_RELAXED);
}
static int picture_shown_locked(void)
{
    return confirm_tries >= RKVOP_CONFIRM_WRITES && !(io.read(io.context, PIE_VOP2_CFG_DONE) & (1U << 1)) &&
        gpud_rkvop_latched(&io, &plan);
}
static void complete_locked(void)
{
    memcpy(current, queued, sizeof(current));
    completed = (struct gpud_display_update){
        .kind = notify_commit?GPUD_DISPLAY_PRESENTED:GPUD_DISPLAY_VBLANK, .output_id = 1, .cookie = cookie,
        .sequence = sequence, .timestamp_ns = timestamp, .generation = generation,
        .direct=!!(current[0].state.flags&GPUD_DISPLAY_STATE_DIRECT) };
    pending = submitted = 0;
}
static void interrupt(void *argument)
{
    (void)argument;
    uint64_t now = monotonic_ns();
    unsigned int wake = 0, presented = 0;
    pthread_mutex_lock(&lock);
    if (sleeping || gpud_device_error(GPUD_DEVICE_DISPLAY)) {
        pthread_mutex_unlock(&lock);
        irq_record(0, RKVOP_IRQ_IGNORED);
        return;
    }
    uint32_t status = io.read(io.context, PIE_VOP2_INTR_STATUS1) & 0x2fdU;
    if (status) io.write(io.context, PIE_VOP2_INTR_CLR1, status << 16 | status);
    if (wake_pending || closing) {
        pthread_mutex_unlock(&lock);
        irq_record(status, RKVOP_IRQ_IGNORED);
        return;
    }
    if (status & PIE_VOP2_FS) {
        uint64_t period = frame_ns(), frames = 1;
        if (!fs_enabled && period && timestamp && now > timestamp) frames = (now - timestamp + period / 2) / period;
        sequence += frames ? frames : 1;
        timestamp = now;
        if (vblank && sequence>=vblank_due()) wake = 1;
        unsigned int latched = pending && submitted && !(io.read(io.context, PIE_VOP2_CFG_DONE) & (1U << 1));
        if (latched && confirm) {
            if (!confirm_late && picture_shown_locked()) confirm = 0;
            else {
                latched = 0;
                if (!confirm_late) wake = 1;
            }
        }
        if (latched) {
            wake = 1;
            complete_locked();
            presented = 1;
        }
        if (pending || vblank) {
            fs_idle = 0;
            fs_enabled = 1;
        } else if (!fs_enabled) {
            io.write(io.context, PIE_VOP2_INTR_EN1, 0x00010000U);
        } else if (++fs_idle >= RKVOP_FS_LINGER) {
            io.write(io.context, PIE_VOP2_INTR_EN1, 0x00010000U);
            fs_enabled = 0;
        }
    }
    pthread_mutex_unlock(&lock);
    if (wake) gpud_loop_wake(GPUD_LOOP_DISPLAY, GPUD_WAKE_DISPLAY);
    irq_record(status, (wake ? RKVOP_IRQ_WAKE : 0) | (presented ? RKVOP_IRQ_PRESENTED : 0));
}
static void wake_begin_locked(void)
{
    sleeping = 0;
    wake_pending = 1;
    fs_enabled = 0;
    fs_idle = 0;
    standby_since = 0;
    standby_reported = 0;
    wake_count++;
    confirm_at = monotonic_ns();
    confirm = confirm_tries = confirm_late = 0;
    wake_console = 0;
    console_attempts = 0;
    console_retry_at = 0;
}
static int panel_waking_locked(void)
{
    if (!sleeping && !wake_pending && (io.read(io.context, PIE_VOP2_VP1) & (1U << 31)))
        wake_begin_locked();
    return sleeping || wake_pending;
}
void gpud_display_resume_notify(unsigned long long resume)
{
    pthread_mutex_lock(&lock);
    unsigned int armed = selecting || selected, held = pending && submitted;
    if (armed) wake_begin_locked();
    pthread_mutex_unlock(&lock);
    fprintf(stderr, "pie-gpud: rkvop display resume sequence=%llu selected=%u in_flight=%u\n", resume, armed, held);
    if (armed) gpud_loop_wake(GPUD_LOOP_DISPLAY, GPUD_WAKE_DISPLAY);
}
static void power_callback(void *ref, io_service_t service, natural_t message, void *argument)
{
    (void)ref; (void)service;
    if (message == kIOMessageSystemWillSleep) {
        pthread_mutex_lock(&lock);
        sleeping = 1;
        io.write(io.context, PIE_VOP2_INTR_EN1, 0x00010000U);
        fs_enabled = 0;
        unsigned int retrying = wake_pending || confirm_tries;
        pthread_mutex_unlock(&lock);
        if (retrying) gpud_loop_wake(GPUD_LOOP_DISPLAY, GPUD_WAKE_DISPLAY);
    } else if (message == kIOMessageSystemHasPoweredOn) {
        pthread_mutex_lock(&lock);
        wake_begin_locked();
        pthread_mutex_unlock(&lock);
        gpud_loop_wake(GPUD_LOOP_DISPLAY, GPUD_WAKE_DISPLAY);
    }
    if (message == kIOMessageCanSystemSleep || message == kIOMessageSystemWillSleep) {
        uint64_t token = (uintptr_t)argument;
        kern_return_t result = IOConnectCallScalarMethod(power_connection, kPMAllowPowerChange, &token, 1, NULL, NULL);
        if (result) fprintf(stderr, "pie-gpud: rkvop power acknowledgement failed result=%#x\n", result);
    }
}
static void *power_run(void *argument)
{
    (void)argument;
    CFRunLoopSourceRef source = IONotificationPortGetRunLoopSource(power_port);
    CFRunLoopAddSource(CFRunLoopGetCurrent(), source, kCFRunLoopDefaultMode);
    while (!__atomic_load_n(&power_stopping, __ATOMIC_ACQUIRE))
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.1, true);
    CFRunLoopRemoveSource(CFRunLoopGetCurrent(), source, kCFRunLoopDefaultMode);
    return NULL;
}
static int query_boot_mode(PIEGfxBootMode *info,struct gpud_display_mode *out)
{
    size_t size=sizeof(*info);
    kern_return_t result=IOConnectCallStructMethod(gpud_display_connection(),kPIEGfxGetBootMode,NULL,0,info,&size);
    if (result || size!=sizeof(*info)) return -EIO;
    return gpud_rkvop_mode(info,out);
}
int gpud_rkvop_start(void)
{
    if (!(gpud_target_available(kPIEGfxTargetVOP2))) return -ENODEV;
    PIEGfxBootMode info = {0};
    int error=query_boot_mode(&info,&mode);
    if (error) return error;
    pixel_clock_hz = info.pixelClockHz;
    memory_type = kPIEGfxRegionBase + info.regionIndex;
    mach_vm_size_t length = 0;
    kern_return_t result = IOConnectMapMemory64(gpud_display_connection(), memory_type, mach_task_self(), &mapping, &length, kIOMapAnywhere);
    if (result || length < 0x4000) return -EIO;
    io = (struct pie_vop2_io){ (void *)(uintptr_t)mapping, read_register, write_register };
    if (!(io.read(io.context, 0x0c00) & (1U << 31))) {
        fprintf(stderr,"pie-gpud: rkvop requires idle VP0\n");
        gpud_rkvop_stop(); return -EINVAL;
    }
    pthread_mutex_lock(&lock);
    selecting = 1;
    pthread_mutex_unlock(&lock);
    uint64_t wanted = kPIEGfxExtensionDisplayResume, granted = 0;
    uint32_t count = 1;
    kern_return_t negotiated = IOConnectCallScalarMethod(gpud_display_connection(), kPIEGfxNegotiateExtensions,
        &wanted, 1, &granted, &count);
    fprintf(stderr, "pie-gpud: rkvop display resume events=%d result=%#x\n",
        !negotiated && count == 1 && (granted & kPIEGfxExtensionDisplayResume) != 0, negotiated);
    if (gpud_stats_enabled() && !gpud_stats_register(irq_report)) __atomic_store_n(&irq_stats, 1, __ATOMIC_RELAXED);
    irq = gpud_irq_attach_index(info.interruptIndex, interrupt, NULL);
    if (!irq) { gpud_rkvop_stop(); return -EIO; }
    io_service_t root = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOPMrootDomain"));
    power_port = IONotificationPortCreate(kIOMainPortDefault);
    result = root && power_port && IONotificationPortGetRunLoopSource(power_port) ?
        IOServiceOpen(root, mach_task_self(), 0, &power_connection) : kIOReturnNotFound;
    if (!result) result = IOServiceAddInterestNotification(power_port, root, kIOAppPowerStateInterest,
        power_callback, NULL, &power_notifier);
    if (root) IOObjectRelease(root);
    if (result) {
        fprintf(stderr, "pie-gpud: rkvop power notification registration failed result=%#x\n", result);
        gpud_rkvop_stop();
        return -EIO;
    }
    power_stopping = 0;
    if (pthread_create(&power_thread, NULL, power_run, NULL)) { gpud_rkvop_stop(); return -EIO; }
    power_started = 1;
    pthread_mutex_lock(&lock);
    selecting = 0;
    selected = 1;
    int waking = panel_waking_locked();
    if (!waking) fs_want(monotonic_ns());
    pthread_mutex_unlock(&lock);
    gpud_platform_irq_enable(irq);
    if (waking) gpud_loop_wake(GPUD_LOOP_DISPLAY, GPUD_WAKE_DISPLAY);
    fprintf(stderr, "pie-gpud: rkvop DSI-1 %ux%u refresh=%u clock_hz=%llu primary=Esmart0 HUD=Smart0\n",
        mode.hdisplay, mode.vdisplay, mode.vrefresh, info.pixelClockHz);
    return 0;
}

unsigned long long gpud_rkvop_capabilities(void)
{
    return GPUD_DISPLAY_CAP_AVAILABLE | GPUD_DISPLAY_CAP_SURFACES | GPUD_DISPLAY_CAP_ATOMIC |
        GPUD_DISPLAY_CAP_VBLANK | GPUD_DISPLAY_CAP_TIMELINES | GPUD_DISPLAY_CAP_PLANES | GPUD_DISPLAY_CAP_HUD |
        GPUD_DISPLAY_CAP_HOTPLUG;
}
int gpud_rkvop_outputs(unsigned int index, struct gpud_display_output *output, unsigned int *count, unsigned long long *generation_out)
{
    memset(output, 0, sizeof(*output));
    *count = 1; *generation_out = generation;
    if (index) return -ENOENT;
    output->id = output->connection = output->enabled = output->mode_count = 1;
    memcpy(output->name, "DSI-1", sizeof("DSI-1"));
    output->modes[0] = output->current_mode = mode;
    return 0;
}
int gpud_rkvop_planes(unsigned int first, struct gpud_display_plane *planes, unsigned int *count)
{
    *count = 2;
    struct gpud_display_plane all[2]={0};
    all[0] = (struct gpud_display_plane){ .id = GPUD_RKVOP_PRIMARY, .output_count = 1, .possible_outputs={1},
        .type = GPUD_DISPLAY_PLANE_PRIMARY, .flags = GPUD_DISPLAY_PLANE_CAN_SCALE,
        .format_count=2,.formats={{.fourcc=GPUD_DISPLAY_FOURCC_XRGB8888},{.fourcc=GPUD_DISPLAY_FOURCC_ARGB8888}},
        .min_scale=32769,.max_scale=524288,.min_alpha=65535,.max_alpha=65535,
        .max_width = 4096, .max_height = 2304, .zpos = 0, .name = "Esmart0" };
    all[1] = (struct gpud_display_plane){ .id = GPUD_RKVOP_HUD, .output_count = 1, .possible_outputs={1},
        .type = GPUD_DISPLAY_PLANE_HUD, .flags = GPUD_DISPLAY_PLANE_CAN_ALPHA|GPUD_DISPLAY_PLANE_RESERVED,
        .format_count=1,.formats={{.fourcc=GPUD_DISPLAY_FOURCC_ARGB8888}},
        .min_scale=65536,.max_scale=65536,.max_alpha=65535,.max_width = 4096, .max_height = 2304,
        .zpos = 1, .name = "Smart0" };
    if (first>2) return -EINVAL;
    for (unsigned int i=first;i<2;i++) planes[i-first]=all[i];
    return 0;
}
static int surface(unsigned int port, struct gpud_surface *out)
{
    struct gpud_surface info;
    int error = gpud_surface_lookup(port, &info);
    if (error) return error;
    for (unsigned int i = 0; i < RKVOP_CACHE; i++) if (cache[i].handle && cache[i].identity == info.identity) {
        *out = cache[i]; return 0;
    }
    for (unsigned int i = 0; i < RKVOP_CACHE; i++) if (!cache[i].handle) {
        error = gpud_surface_pin(port, &info);
        if (error) return error;
        if (info.bus >= (1ULL << 32) || info.length > (1ULL << 32) - info.bus) {
            fprintf(stderr, "pie-gpud: rkvop surface=%u refused: contiguous scanout must be below 4 GB bus=%#llx bytes=%llu\n",
                info.identity, info.bus, info.length);
            gpud_surface_release(info.handle);
            return -EINVAL;
        }
        cache[i] = *out = info;
        return 0;
    }
    return -ENOSPC;
}
static int queue_images(const struct gpud_rkvop_image *images, uint64_t value, unsigned int notify)
{
    if (gpud_device_error(GPUD_DEVICE_DISPLAY)) return -EIO;
    if ((pending && notify_commit) || completed.kind || sleeping || wake_pending) return -EBUSY;
    int error = gpud_rkvop_plan(&io, &mode, images, &plan);
    if (error) return error;
    memcpy(queued, images, sizeof(queued));
    cookie = value; notify_commit = notify; pending = 1;
    fs_want(monotonic_ns());
    for (unsigned int i=0;i<plan.count;i++) {
        uint32_t offset=plan.writes[i].offset;
        if (owned && offset>=PIE_VOP2_SMART0 && offset<PIE_VOP2_SMART0+0x200U) continue;
        io.write(io.context,offset,plan.writes[i].value);
    }
    submitted = 1;
    confirm = confirm_tries = !owned;
    confirm_late = 0;
    confirm_at = confirm_since = monotonic_ns();
    return 0;
}

int gpud_rkvop_hud(unsigned int id,unsigned int index)
{
    if (gpud_device_error(GPUD_DEVICE_DISPLAY)) return -EIO;
    unsigned int port,w,h;
    int error=gpud_hud_buffer(id,index,&port,&w,&h);
    if (error || id!=1) return error?error:-EINVAL;
    pthread_mutex_lock(&lock);
    struct gpud_surface image;
    if (sleeping || wake_pending || closing) error=GPUD_HUD_DEFERRED;
    else if (!owned) error=-ENOENT;
    else error=surface(port,&image);
    if (!error) {
        io.write(io.context,PIE_VOP2_SMART0+0x14,(uint32_t)image.bus);
        io.write(io.context,PIE_VOP2_CFG_DONE,(PIE_VOP2_DONE<<16)|PIE_VOP2_DONE);
        current[1].surface=image;
        if (pending) queued[1].surface=image;
    }
    pthread_mutex_unlock(&lock); return error;
}
static void wake_retry(void *context, unsigned long long now)
{
    (void)context; (void)now;
    gpud_loop_wake(GPUD_LOOP_DISPLAY, GPUD_WAKE_DISPLAY);
}
static void count_frames_locked(uint64_t now)
{
    uint64_t period = frame_ns(), frames = period && timestamp && now > timestamp ? (now - timestamp) / period : 0;
    unsigned int waiting = io.read(io.context, PIE_VOP2_INTR_STATUS1) & PIE_VOP2_FS;
    if (waiting) io.write(io.context, PIE_VOP2_INTR_CLR1, PIE_VOP2_FS << 16 | PIE_VOP2_FS);
    if (!frames && (waiting || !timestamp)) frames = 1;
    if (!frames) return;
    sequence += frames;
    if (now > timestamp) timestamp = now;
}
static int confirm_picture_locked(uint64_t now, uint64_t *retry_at)
{
    if (io.read(io.context, PIE_VOP2_VP1) & (1U << 31)) { *retry_at = now + RKVOP_WAKE_SLOW_NS; return 0; }
    unsigned long long ms = (now - confirm_at) / 1000000ULL;
    const char *cause = wake_pending ? "wake" : "commit";
    if (picture_shown_locked()) {
        if (wake_pending || confirm_late)
            fprintf(stderr, "pie-gpud: rkvop picture back %llu ms after %s tries=%u\n", ms, cause, confirm_tries);
        return 1;
    }
    if (!confirm_tries) {
        confirm_since = now;
        if (!pending) { memcpy(queued, current, sizeof(queued)); pending = 1; notify_commit = 0; }
    } else if (!confirm_late && now - confirm_since >= RKVOP_WAKE_REPORT_NS) {
        confirm_late = 1;
        confirm_next = now;
        fprintf(stderr, "pie-gpud: rkvop picture not back %llu ms after %s tries=%u config=%#x ports=%#x primary=%#x address=%#x; "
            "commits get EBUSY, trying every %llu ms\n", ms, cause, confirm_tries, io.read(io.context, PIE_VOP2_CFG_DONE),
            io.read(io.context, PIE_VOP2_PORT_SEL), io.read(io.context, PIE_VOP2_ESMART0 + 0x10),
            io.read(io.context, PIE_VOP2_ESMART0 + 0x14), RKVOP_WAKE_SLOW_NS / 1000000ULL);
    }
    if (!confirm_late || now >= confirm_next) {
        if (!confirm_tries || !(io.read(io.context, PIE_VOP2_CFG_DONE) & (1U << 1))) {
            if (gpud_rkvop_plan(&io, &mode, queued, &plan)) return -EIO;
            gpud_rkvop_apply(&io, &plan);
            submitted = 1;
            confirm_tries++;
        }
        confirm_next = now + (confirm_late ? RKVOP_WAKE_SLOW_NS : RKVOP_WAKE_RETRY_NS);
    }
    *retry_at = confirm_next;
    return 0;
}
int gpud_rkvop_poll(struct gpud_display_update *update)
{
    if (gpud_device_error(GPUD_DEVICE_DISPLAY)) return -EIO;
    memset(update, 0, sizeof(*update));
    pthread_mutex_lock(&lock);
    uint64_t now = monotonic_ns(), retry_at = 0, console_wake = 0;
    unsigned int attempt = 0;
    if (sleeping) gpud_loop_timer_cancel(GPUD_LOOP_DISPLAY, RKVOP_WAKE_TIMER);
    unsigned int running = wake_pending && !sleeping && !(io.read(io.context, PIE_VOP2_VP1) & (1U << 31));
    if (running && (closing || (!owned && !acquired)) && !wake_console && console_attempts < RKVOP_CONSOLE_ATTEMPTS) {
        if (now < console_retry_at) retry_at = console_retry_at;
        else {
            console_wake = wake_count;
            attempt = ++console_attempts;
            wake_console = 1;
        }
    } else if (running && wake_console != 1) {
        if (standby_reported)
            fprintf(stderr, "pie-gpud: rkvop VP1 left standby %llu ms after wake\n",
                (unsigned long long)((monotonic_ns() - standby_since) / 1000000ULL));
        standby_since = 0;
        standby_reported = 0;
        int back = !owned || closing ? 1 : confirm_picture_locked(now, &retry_at);
        if (back) {
            gpud_loop_timer_cancel(GPUD_LOOP_DISPLAY, RKVOP_WAKE_TIMER);
            wake_pending = confirm_tries = 0;
            if (closing) {
                pthread_mutex_unlock(&lock);
                return 0;
            }
            wake_console = console_attempts = 0;
            if (back < 0) { pthread_mutex_unlock(&lock); return back; }
            fs_want(monotonic_ns());
            if (wake_acquired) {
                wake_acquired = 0;
                *update = (struct gpud_display_update){ .kind = GPUD_DISPLAY_HOTPLUG, .generation = ++generation };
                pthread_mutex_unlock(&lock);
                return 1;
            }
        }
    }
    if (!sleeping && !wake_pending && confirm_tries) {
        int waiting = pending && confirm && !closing, shown = waiting ? confirm_picture_locked(now, &retry_at) : 1;
        if (waiting && shown > 0) {
            count_frames_locked(now);
            complete_locked();
        }
        if (shown) {
            gpud_loop_timer_cancel(GPUD_LOOP_DISPLAY, RKVOP_WAKE_TIMER);
            confirm = confirm_tries = 0;
        }
        if (shown < 0) { pthread_mutex_unlock(&lock); return shown; }
    }
    if (!sleeping && !wake_pending && completed.kind) {
        *update = completed;
        completed.kind = 0;
    } else if (!sleeping && !wake_pending && vblank && sequence>=vblank_due() && sequence != last_vblank) {
        last_vblank = sequence;
        *update = (struct gpud_display_update){ .kind = GPUD_DISPLAY_VBLANK,
            .output_id = 1, .sequence = sequence, .timestamp_ns = timestamp, .generation = generation };
    }
    if (update->kind) {
        update->hud_latched=!(io.read(io.context,PIE_VOP2_CFG_DONE)&(1U<<1));
        update->refresh_ns=frame_ns();
    }
    if (wake_pending && !sleeping && !running) {
        if (!standby_since) standby_since = now;
        uint64_t waited = now - standby_since;
        retry_at = now + (waited < RKVOP_WAKE_FAST_FOR_NS ? RKVOP_WAKE_RETRY_NS : RKVOP_WAKE_SLOW_NS);
        if (waited >= RKVOP_WAKE_REPORT_NS && !standby_reported) {
            standby_reported = 1;
            fprintf(stderr, "pie-gpud: rkvop VP1 still in standby %llu ms after wake; commits get EBUSY, polling every %llu ms\n",
                (unsigned long long)(waited / 1000000ULL), RKVOP_WAKE_SLOW_NS / 1000000ULL);
        }
    }
    pthread_mutex_unlock(&lock);
    if (attempt) {
        int shown = gpud_console_shown();
        pthread_mutex_lock(&lock);
        if (wake_pending && !sleeping && wake_count == console_wake) {
            wake_console = shown ? 0 : 2;
            if (shown && attempt < RKVOP_CONSOLE_ATTEMPTS)
                retry_at = console_retry_at = monotonic_ns() + (RKVOP_WAKE_RETRY_NS << (attempt - 1));
        }
        pthread_mutex_unlock(&lock);
        fprintf(stderr, "pie-gpud: rkvop console restore after wake attempt=%u result=%d\n", attempt, shown);
        if (!retry_at) gpud_loop_wake(GPUD_LOOP_DISPLAY, GPUD_WAKE_DISPLAY);
    }
    if (retry_at) gpud_loop_timer_set(GPUD_LOOP_DISPLAY, RKVOP_WAKE_TIMER, retry_at, wake_retry, NULL);
    return update->kind != 0;
}
int gpud_rkvop_defer_close(void)
{
    if (gpud_device_error(GPUD_DEVICE_DISPLAY)) return 0;
    pthread_mutex_lock(&lock);
    int defer = selected && panel_waking_locked();
    if (defer) closing = 1;
    pthread_mutex_unlock(&lock);
    return defer;
}
int gpud_rkvop_close(void)
{
    if (gpud_device_error(GPUD_DEVICE_DISPLAY)) return -EIO;
    pthread_mutex_lock(&lock);
    closing=1;
    int error = selected && (sleeping || wake_pending) ? -EBUSY : 0;
    if (selected && !error && wake_console != 2 &&
        (console_attempts == RKVOP_CONSOLE_ATTEMPTS || gpud_console_shown())) error = -EIO;
    if (!error) {
        pending = submitted = notify_commit = owned = acquired = vblank = closing = 0;
        wake_acquired = wake_console = console_attempts = 0;
        if (confirm_tries) gpud_loop_timer_cancel(GPUD_LOOP_DISPLAY, RKVOP_WAKE_TIMER);
        confirm = confirm_tries = 0;
        memset(vblank_targets,0,sizeof(vblank_targets));
        completed.kind = 0;
        memset(current, 0, sizeof(current)); memset(queued, 0, sizeof(queued));
        if (!sleeping && !wake_pending) for (unsigned int i = 0; i < RKVOP_CACHE; i++) {
            if (cache[i].handle) gpud_surface_release(cache[i].handle);
            memset(&cache[i], 0, sizeof(cache[i]));
        }
    }
    pthread_mutex_unlock(&lock);
    return error;
}
int gpud_rkvop_stop(void)
{
    if (power_started) { __atomic_store_n(&power_stopping, 1, __ATOMIC_RELEASE); pthread_join(power_thread, NULL); power_started = 0; }
    if (power_notifier) { IOObjectRelease(power_notifier); power_notifier = 0; }
    if (power_port) { IONotificationPortDestroy(power_port); power_port = NULL; }
    if (power_connection) { IOServiceClose(power_connection); power_connection = 0; }
    if (mapping) {
        pthread_mutex_lock(&lock);
        if (!sleeping) {
            io.write(io.context, PIE_VOP2_INTR_EN1, 0x00010000U);
            io.write(io.context, PIE_VOP2_INTR_CLR1, 0x00010001U);
        }
        fs_enabled = 0;
        pthread_mutex_unlock(&lock);
    }
    if (irq) { gpud_platform_irq_detach(irq); irq = NULL; }
    int error = gpud_rkvop_close();
    pthread_mutex_lock(&lock);
    selecting = selected = 0;
    pthread_mutex_unlock(&lock);
    if (mapping) {
        if (IOConnectUnmapMemory64(gpud_display_connection(), memory_type, mach_task_self(), mapping)) error = -EIO;
        mapping = 0;
    }
    return error;
}

void gpud_rkvop_retired(void)
{
    pthread_mutex_lock(&lock);
    for (unsigned int i=0;i<RKVOP_CACHE;i++) {
        if (cache[i].handle) gpud_surface_release(cache[i].handle);
        memset(&cache[i],0,sizeof(cache[i]));
    }
    pending=submitted=notify_commit=owned=acquired=vblank=closing=wake_pending=sleeping=wake_console=0; standby_since=0; standby_reported=0;
    wake_acquired=console_attempts=0; console_retry_at=0;
    memset(vblank_targets,0,sizeof(vblank_targets));
    completed.kind=0;
    memset(current,0,sizeof(current)); memset(queued,0,sizeof(queued));
    pthread_mutex_unlock(&lock);
}
static void rkvop_evict(unsigned int identity)
{
    pthread_mutex_lock(&lock);
    for (unsigned int i=0;i<RKVOP_CACHE;i++) if (cache[i].handle && cache[i].identity==identity) {
        gpud_surface_release(cache[i].handle); memset(&cache[i],0,sizeof(cache[i]));
    }
    pthread_mutex_unlock(&lock);
}

static int rkvop_state(const struct gpud_display_state *s,int test_only)
{
    if (gpud_device_error(GPUD_DEVICE_DISPLAY)) return -EIO;
    if (!s->enabled || s->count!=1 || s->output_id!=1 ||
        s->planes[0].plane_id!=GPUD_RKVOP_PRIMARY || memcmp(&s->mode,&mode,sizeof(mode))) return -EINVAL;
    pthread_mutex_lock(&lock);
    int error=0;
    if (sleeping || wake_pending || (!test_only && ((pending && notify_commit) || completed.kind))) error=-EBUSY;
    if (!owned && !(s->flags&GPUD_DISPLAY_ALLOW_MODESET)) error=-EINVAL;
    struct gpud_rkvop_image images[2]={0};
    images[0].state=s->planes[0]; images[0].enabled=1; images[1]=current[1];
    if (!error) error=gpud_display_surface(s->ports[0],&images[0].surface);
    struct gpud_rkvop_plan checked;
    if (!error) error=gpud_rkvop_plan(&io,&mode,images,&checked);
    if (!error && !test_only && !owned) {
        unsigned int port=0,w=0,h=0;
        error=gpud_hud_prepare(1,mode.hdisplay,mode.vdisplay,&port,&w,&h);
        if (!error) error=surface(port,&images[1].surface);
        images[1].enabled=1;
        images[1].state=(struct gpud_display_plane_state){.plane_id=GPUD_RKVOP_HUD,.output_id=1,
            .format=GPUD_DISPLAY_FOURCC_ARGB8888,.src_w=w,.src_h=h,.dst_w=w,.dst_h=h,.dst_x=mode.hdisplay-w,.alpha=65535};
    }
    if (!error && !test_only) {
        error=queue_images(images,s->cookie,1);
        if (!error) { owned=1; last_vblank=sequence; }
    }
    pthread_mutex_unlock(&lock); return error;
}
static int rkvop_check_state(const struct gpud_display_state *s,void **prepared)
{ *prepared=NULL; return rkvop_state(s,1); }
static int rkvop_commit_state(const struct gpud_display_state *s,void *prepared)
{ (void)prepared; return rkvop_state(s,0); }
static int rkvop_vblank(unsigned int id,unsigned long long *seq,unsigned long long *stamp,unsigned long long *refresh)
{
    if (id!=1) return -ENOENT;
    pthread_mutex_lock(&lock); catch_up(monotonic_ns()); *seq=sequence; *stamp=timestamp;
    *refresh=frame_ns();
    pthread_mutex_unlock(&lock); return 0;
}
static int rkvop_acquire(unsigned int flags)
{
    (void)flags;
    int error = gpud_set_graphics(1);
    pthread_mutex_lock(&lock);
    if (!error) {
        acquired = 1;
        wake_acquired = panel_waking_locked();
        wake_console = 0;
    }
    pthread_mutex_unlock(&lock);
    return error;
}
static int rkvop_vblank_arm(unsigned int id,unsigned long long target,unsigned int source)
{
    if (id!=1 || source>=3) return -EINVAL;
    pthread_mutex_lock(&lock);
    catch_up(monotonic_ns());
    vblank_targets[source]=target; vblank=vblank_due()!=0;
    if (vblank) fs_want(monotonic_ns());
    unsigned int wake=target && sequence>=target;
    pthread_mutex_unlock(&lock);
    if (wake) gpud_loop_wake(GPUD_LOOP_DISPLAY,GPUD_WAKE_DISPLAY);
    return 0;
}
static unsigned long long rkvop_generation(void) { return generation; }
const struct gpud_display_ops gpud_rkvop_display_ops = {
    .name = "rkvop", .generation=rkvop_generation, .vblank=rkvop_vblank, .vblank_arm=rkvop_vblank_arm, .evict = rkvop_evict, .outputs = gpud_rkvop_outputs, .planes = gpud_rkvop_planes,
    .check = rkvop_check_state, .commit = rkvop_commit_state, .hud_swap = gpud_rkvop_hud,
    .poll = gpud_rkvop_poll, .close = gpud_rkvop_close, .acquire = rkvop_acquire
};
