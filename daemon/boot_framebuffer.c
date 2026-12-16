/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include <IOKit/IOKitLib.h>
#include <IOKit/IODataQueueClient.h>
#include <mach/mach_time.h>
#include <PIEBootFramebuffer.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gpud.h"
#include "gpud_darwin.h"
#include "gpud_bootfb.h"
#include "gpud_bootfb_policy.h"
#include "gpud_scanout.h"
#include "gpud_hud.h"
#include "gpud_loop.h"
static io_connect_t connection;
static PIEBootFramebufferInfo info;
static struct gpud_display_mode mode;
static int selected, copy_enabled, owned, pending, failed;
static unsigned int hud_index, hud_ready, hud_timer, event_ready, event_source, backpressure, delivering_hud;
static unsigned long long pending_generation, pending_cookie, last_sequence, hotplug;
static PIEBootFramebufferEvent pending_event;
static IODataQueueMemory *event_queue;
static mach_vm_address_t event_mapping;
static mach_port_t notification;
static mach_timebase_info_data_t event_timebase;
static IOSurfaceRef copy_base, copy_frame;
static mach_port_t copy_port;
static int scene_stale, copy_stats;
static unsigned long long stat_frames, stat_direct, stat_scene, stat_present, stat_present_max;
enum { COPY_CLIENT=1, COPY_HUD=2 };
static void copy_record(int direct,unsigned long long scene,unsigned long long present)
{
    if (!copy_stats) return;
    __atomic_add_fetch(&stat_frames,1,__ATOMIC_RELAXED);
    if (direct) __atomic_add_fetch(&stat_direct,1,__ATOMIC_RELAXED);
    __atomic_add_fetch(&stat_scene,scene,__ATOMIC_RELAXED);
    __atomic_add_fetch(&stat_present,present,__ATOMIC_RELAXED);
    if (present>__atomic_load_n(&stat_present_max,__ATOMIC_RELAXED)) __atomic_store_n(&stat_present_max,present,__ATOMIC_RELAXED);
}
static void copy_report(unsigned long long elapsed)
{
    unsigned long long frames=__atomic_exchange_n(&stat_frames,0,__ATOMIC_RELAXED);
    unsigned long long direct=__atomic_exchange_n(&stat_direct,0,__ATOMIC_RELAXED);
    unsigned long long scene=__atomic_exchange_n(&stat_scene,0,__ATOMIC_RELAXED);
    unsigned long long present=__atomic_exchange_n(&stat_present,0,__ATOMIC_RELAXED);
    unsigned long long present_max=__atomic_exchange_n(&stat_present_max,0,__ATOMIC_RELAXED);
    if (!frames) return;
    fprintf(stderr,"pie-gpud: copy frames_hz=%.2f direct=%llu composed=%llu scene_us_each=%.1f present_us_each=%.1f present_max_us=%.1f\n",
        frames*1e9/elapsed,direct,frames-direct,scene/1e3/frames,present/1e3/frames,present_max/1e3);
}
static int normalize(kern_return_t error)
{
    switch ((uint32_t)error) {
    case KERN_SUCCESS: return 0;
    case kPIEBootFramebufferStale: return -ESTALE;
    case kIOReturnBadArgument: return -EINVAL;
    case kIOReturnNotFound: return -ENOENT;
    case kIOReturnNoMemory: return -ENOMEM;
    case kIOReturnNoSpace: case kIOReturnBusy: case kIOReturnExclusiveAccess: return -EBUSY;
    case kIOReturnNotPrivileged: case kIOReturnNotPermitted: return -EACCES;
    case kIOReturnNotReady: failed=gpud_device_fail(GPUD_DEVICE_DISPLAY); return failed;
    default: return -EIO;
    }
}
static void free_frames(void)
{
    gpud_loop_timer_cancel(GPUD_LOOP_DISPLAY,1); hud_timer=0;
    if (copy_port) mach_port_deallocate(mach_task_self(),copy_port);
    if (copy_base) CFRelease(copy_base);
    if (copy_frame) CFRelease(copy_frame);
    copy_base=copy_frame=NULL; copy_port=0; hud_ready=0; scene_stale=0;
}
static int query_binding(unsigned int selector)
{
    if (failed) return failed;
    PIEBootFramebufferInfo next={0}; size_t size=sizeof(next);
    kern_return_t result=IOConnectCallStructMethod(connection,selector,NULL,0,&next,&size);
    if (result==kIOReturnNotReady && !selected && !owned) return -ENODEV;
    if (result) return normalize(result);
    unsigned int pixel=next.pixelFormat==kPIEBootFramebufferPixelFormatXRGB8888?4:
        next.pixelFormat==kPIEBootFramebufferPixelFormatRGB565?2:0;
    if (size!=sizeof(next) || next.version!=kPIEBootFramebufferInterfaceVersion || next.size!=sizeof(next) ||
        !next.generation || next.reserved || next.capabilities!=kPIEBootFramebufferCopy ||
        next.width<8 || next.width>kPIEBootFramebufferMaxDimension || next.height<16 ||
        next.height>kPIEBootFramebufferMaxDimension || !pixel || next.bytesPerRow%pixel ||
        next.bytesPerRow<(uint64_t)next.width*pixel || (uint64_t)next.bytesPerRow*next.height>kPIEBootFramebufferMaxBytes)
        return -EIO;
    if (info.generation && info.generation!=next.generation) hotplug=next.generation;
    if (info.width!=next.width || info.height!=next.height) free_frames();
    info=next; gpud_bootfb_mode(&mode,info.width,info.height);
    return 0;
}
static void drain_events(void)
{
    if (!event_queue) return;
    while (IODataQueueDataAvailable(event_queue)) {
        PIEBootFramebufferEvent event={0}; uint32_t size=sizeof(event);
        if (IODataQueueDequeue(event_queue,&event,&size) || size!=sizeof(event) || !event.generation ||
            !event.sequence || event.sequence<=last_sequence ||
            (event.type!=kPIEBootFramebufferCompleted && event.type!=kPIEBootFramebufferFailed) ||
            (event.type==kPIEBootFramebufferCompleted)!=(event.result==0)) { failed=-EIO; break; }
        last_sequence=event.sequence;
        if (pending && !event_ready) {
            if (event.generation!=pending_generation) { failed=-EIO; break; }
            pending_event=event; event_ready=1;
        }
        if (event.result==(uint32_t)kIOReturnNotReady) normalize((kern_return_t)event.result);
    }
}
static void copy_notification(void *context,void *message,const void *identity)
{
    (void)context; (void)message; (void)identity;
    drain_events();
    if ((backpressure || (pending && !event_ready)) && !failed) {
        backpressure=0;
        if (query_binding(kPIEBootFramebufferGetInfo)) failed=-EIO;
        drain_events();
    }
    gpud_loop_wake(GPUD_LOOP_DISPLAY,GPUD_WAKE_DISPLAY);
}
int gpud_bootfb_events_start(void)
{
    if (!connection || event_source || failed) return 0;
    if (gpud_loop_source(GPUD_LOOP_DISPLAY,notification,copy_notification,NULL)) { failed=-EIO; return failed; }
    event_source=1; return 0;
}
int gpud_bootfb_start(void)
{
    if (failed || gpud_device_error(GPUD_DEVICE_DISPLAY)) return -EIO;
    if (connection) return failed;
    io_service_t service=IOServiceGetMatchingService(kIOMainPortDefault,IOServiceMatching(kPIEBootFramebufferClass));
    if (!service) return -ENODEV;
    kern_return_t result=IOServiceOpen(service,mach_task_self(),kPIEGfxCopyClient,&connection);
    IOObjectRelease(service);
    if (result) { connection=0; return result==kIOReturnNotReady?-ENODEV:normalize(result); }
    int error=query_binding(kPIEBootFramebufferGetInfo);
    if (error) goto fail;
    gpud_device_track(connection,kPIEGfxCopyClient);
    notification=IODataQueueAllocateNotificationPort();
    if (!notification) { error=-ENOMEM; goto fail; }
    mach_vm_size_t size=0;
    result=IOConnectMapMemory64(connection,kPIEGfxEventQueue,mach_task_self(),&event_mapping,&size,kIOMapAnywhere);
    if (result || size<sizeof(IODataQueueMemory)) { error=result?normalize(result):-EIO; goto fail; }
    event_queue=(IODataQueueMemory *)(uintptr_t)event_mapping;
    if (event_queue->queueSize>size-sizeof(*event_queue) || mach_timebase_info(&event_timebase) || !event_timebase.denom) {
        error=-EIO; goto fail;
    }
    result=IOConnectSetNotificationPort(connection,kPIEGfxEventQueue,notification,0);
    if (result) { error=normalize(result); goto fail; }
    if (!copy_stats) copy_stats=gpud_stats_enabled() && !gpud_stats_register(copy_report);
    selected=copy_enabled=1; return 0;
fail:
    gpud_bootfb_stop(); return error;
}
int gpud_bootfb_available(void) { return selected && copy_enabled && !failed && !gpud_device_error(GPUD_DEVICE_DISPLAY); }
unsigned long long gpud_bootfb_capabilities(void)
{
    return gpud_bootfb_available()?GPUD_DISPLAY_CAP_AVAILABLE|GPUD_DISPLAY_CAP_SURFACES|GPUD_DISPLAY_CAP_COPY|
        GPUD_DISPLAY_CAP_HUD|GPUD_DISPLAY_CAP_PLANES|GPUD_DISPLAY_CAP_TIMELINES|GPUD_DISPLAY_CAP_HOTPLUG:0;
}
static int set_graphics(unsigned int graphics)
{
    if (failed) return failed;
    uint64_t values[2]={info.generation,graphics};
    int error=normalize(IOConnectCallScalarMethod(connection,kPIEBootFramebufferSetGraphics,values,2,NULL,NULL));
    owned=!error && graphics;
    return error;
}
int gpud_bootfb_graphics(int graphics)
{
    if (!connection) return -ENODEV;
    if (failed) return failed;
    if (!graphics) {
        int error=owned?set_graphics(0):0;
        drain_events();
        if (backpressure && !failed) { backpressure=0; if (query_binding(kPIEBootFramebufferGetInfo)) return -EIO; drain_events(); }
        return error;
    }
    if (owned) return 0;
    int error=query_binding(kPIEBootFramebufferRefresh);
    return error?error:set_graphics(1);
}
int gpud_bootfb_native_begin(void)
{
    if (!connection) return 0;
    int error=gpud_bootfb_graphics(0);
    return error==-ESTALE?0:error;
}
int gpud_bootfb_native_end(void)
{
    if (!connection) return 0;
    if (failed) return failed;
    return query_binding(kPIEBootFramebufferRefresh);
}
static int refresh_stale(void)
{
    int error=gpud_bootfb_graphics(0);
    if (error && error!=-ESTALE) return error;
    pending=event_ready=0;
    error=query_binding(kPIEBootFramebufferRefresh);
    if (!error) error=set_graphics(1);
    free_frames();
    return error?error:-ESTALE;
}
int gpud_bootfb_outputs(unsigned int index,struct gpud_display_output *output,unsigned int *count,unsigned long long *generation)
{
    memset(output,0,sizeof(*output)); *count=gpud_bootfb_available()?1:0; *generation=info.generation;
    if (!*count || index) return -ENOENT;
    output->id=output->connection=output->enabled=output->mode_count=1;
    memcpy(output->name,"console-copy",sizeof("console-copy"));
    output->current_mode=output->modes[0]=mode; return 0;
}
static int copy_to_console(unsigned int port)
{
    if (failed) return failed;
    if (!owned) return -EINVAL;
    uint64_t values[2]={info.generation,port};
    kern_return_t result=IOConnectCallScalarMethod(connection,kPIEBootFramebufferPresent,values,2,NULL,NULL);
    if (result==kIOReturnNoSpace) backpressure=1;
    return normalize(result);
}
static int load_scene(IOSurfaceRef source)
{
    int error=IOSurfaceLock(source,0,NULL)?-EIO:0;
    if (!error) {
        if (IOSurfaceLock(copy_base,0,NULL)) error=-EIO;
        else {
            const char *src=IOSurfaceGetBaseAddress(source);
            char *base=IOSurfaceGetBaseAddress(copy_base);
            if (!src || !base || IOSurfaceLock(copy_frame,0,NULL)) error=-EIO;
            else {
                char *frame=IOSurfaceGetBaseAddress(copy_frame);
                if (!frame) error=-EIO;
                for (unsigned int y=0;!error && y<mode.vdisplay;y++) {
                    char *row=base+y*IOSurfaceGetBytesPerRow(copy_base);
                    memcpy(row,src+y*IOSurfaceGetBytesPerRow(source),(size_t)mode.hdisplay*4);
                    memcpy(frame+y*IOSurfaceGetBytesPerRow(copy_frame),row,(size_t)mode.hdisplay*4);
                }
                if (IOSurfaceUnlock(copy_frame,0,NULL)) error=-EIO;
            }
            if (IOSurfaceUnlock(copy_base,0,NULL)) error=-EIO;
        }
        if (IOSurfaceUnlock(source,0,NULL)) error=-EIO;
    }
    return error;
}
static int blend_hud(void)
{
    unsigned int port,w,h;
    if (!copy_base || !copy_frame) return -EINVAL;
    if (scene_stale) return -EIO;
    int error=gpud_hud_buffer(1,hud_index,&port,&w,&h);
    IOSurfaceRef hud=error?NULL:IOSurfaceLookupFromMachPort(port);
    if (!hud || IOSurfaceLock(copy_frame,0,NULL)) { if (hud) CFRelease(hud); return -EIO; }
    size_t pitch=IOSurfaceGetBytesPerRow(copy_frame),base_pitch=IOSurfaceGetBytesPerRow(copy_base);
    char *frame=IOSurfaceGetBaseAddress(copy_frame);
    const char *base=IOSurfaceGetBaseAddress(copy_base);
    if (!frame || !base || w>mode.hdisplay || h>mode.vdisplay || IOSurfaceLock(hud,0,NULL)) error=-EIO;
    else {
        size_t hud_pitch=IOSurfaceGetBytesPerRow(hud);
        const char *pixels=IOSurfaceGetBaseAddress(hud);
        if (!pixels) error=-EIO;
        for (unsigned int y=0;!error && y<h;y++) {
            uint32_t *dst=(void *)(frame+y*pitch);
            const uint32_t *src=(const void *)(pixels+y*hud_pitch);
            memcpy(dst+mode.hdisplay-w,base+y*base_pitch+(mode.hdisplay-w)*4,(size_t)w*4);
            for (unsigned int x=0;x<w;x++) {
                uint32_t pixel=src[x],back=dst[mode.hdisplay-w+x],alpha=pixel>>24;
                uint32_t result=0;
                for (unsigned int shift=0;shift<24;shift+=8) {
                    uint32_t channel=((pixel>>shift)&255U)+((((back>>shift)&255U)*(255-alpha)+127)/255);
                    result|=(channel>255?255:channel)<<shift;
                }
                dst[mode.hdisplay-w+x]=result;
            }
        }
        if (IOSurfaceUnlock(hud,0,NULL)) error=-EIO;
    }
    if (IOSurfaceUnlock(copy_frame,0,NULL)) error=-EIO;
    CFRelease(hud);
    return error;
}
static int composite(void)
{
    int error=blend_hud();
    return error?error:copy_to_console(copy_port);
}
static int present(unsigned int port)
{
    unsigned long long started=gpud_loop_now();
    if (!hud_ready || !gpud_hud_shown(1)) {
        int error=copy_to_console(port);
        unsigned long long copied=gpud_loop_now();
        if (error) return error;
        if (hud_ready) scene_stale=1;
        copy_record(1,0,copied-started);
        return 0;
    }
    IOSurfaceRef source=IOSurfaceLookupFromMachPort(port);
    if (!source) return -EINVAL;
    int error=load_scene(source);
    CFRelease(source);
    if (!error) { scene_stale=0; error=blend_hud(); }
    if (error) return error;
    unsigned long long composed=gpud_loop_now();
    error=copy_to_console(copy_port);
    if (!error) copy_record(0,composed-started,gpud_loop_now()-composed);
    return error;
}
static int complete_hud(void)
{
    if (pending!=COPY_HUD || !event_ready) return 0;
    PIEBootFramebufferEvent event=pending_event;
    pending=event_ready=0;
    int error=normalize((kern_return_t)event.result);
    if (error==-ESTALE) return refresh_stale();
    if (error) return error;
    uint64_t stamp=(uint64_t)((__uint128_t)event.timestamp*event_timebase.numer/event_timebase.denom);
    delivering_hud=1;
    gpud_hud_event(1,event.sequence,stamp,1);
    delivering_hud=0;
    return 0;
}
static int submit_copy(unsigned int kind,unsigned int port,unsigned long long cookie)
{
    if (failed) return failed;
    drain_events(); if (failed) return failed;
    int completed=complete_hud(); if (completed) return completed;
    if (pending) return -EBUSY;
    pending=kind; pending_generation=info.generation; pending_cookie=cookie; event_ready=0;
    int error=kind==COPY_HUD?composite():present(port);
    if (error) {
        pending=event_ready=0;
        drain_events();
        if (error==-ESTALE) return refresh_stale();
        if (backpressure && !failed) {
            backpressure=0; int queried=query_binding(kPIEBootFramebufferGetInfo);
            drain_events(); if (queried) return queried;
        }
        return error;
    }
    drain_events();
    if (failed && !event_ready) { pending=0; return failed; }
    gpud_loop_wake(GPUD_LOOP_DISPLAY,GPUD_WAKE_DISPLAY);
    return 0;
}
static void copy_hud_tick(void *context,unsigned long long now);
static int arm_hud_tick(void)
{
    if (hud_timer) return 0;
    int error=gpud_loop_timer_set(GPUD_LOOP_DISPLAY,1,gpud_loop_now()+500000000ULL,copy_hud_tick,NULL);
    hud_timer=!error;
    return error;
}
static void copy_hud_tick(void *context,unsigned long long now)
{
    (void)context;
    hud_timer=0;
    if (!owned || !hud_ready || failed || !gpud_display_service_owns()) return;
    gpud_hud_tick(); gpud_hud_event(1,last_sequence,now,0);
    if (gpud_hud_busy()) arm_hud_tick();
}
int gpud_bootfb_modeset(const struct gpud_display_setting *settings,const unsigned int *ports,unsigned int count)
{
    if (failed) return failed;
    if (!gpud_bootfb_available()) return -ENODEV;
    if (pending) return -EBUSY;
    if (!gpud_bootfb_setting(settings,ports,count,&mode)) return -EINVAL;
    if (!copy_base) copy_base=gpud_copy_create(mode.hdisplay,mode.vdisplay,0x58523234U);
    if (!copy_frame) copy_frame=gpud_copy_create(mode.hdisplay,mode.vdisplay,0x58523234U);
    if (!copy_base || !copy_frame) return -ENOMEM;
    if (!copy_port) copy_port=IOSurfaceCreateMachPort(copy_frame);
    if (!MACH_PORT_VALID(copy_port)) return -ENOMEM;
    unsigned int port,w,h;
    int error=gpud_hud_prepare(1,mode.hdisplay,mode.vdisplay,&port,&w,&h);
    if (error) return error;
    hud_ready=1; hud_index=0;
    error=arm_hud_tick();
    if (error) hud_ready=0;
    return error;
}
int gpud_bootfb_flip(const struct gpud_display_setting *setting,unsigned int port,void *timeline)
{
    if (failed) return failed;
    if (!gpud_bootfb_available()) return -ENODEV;
    if (timeline) return -ENOTSUP;
    if (!owned || setting->output_id!=1 || !port) return -EINVAL;
    return submit_copy(COPY_CLIENT,port,setting->cookie);
}
int gpud_bootfb_poll(struct gpud_display_update *update)
{
    memset(update,0,sizeof(*update));
    drain_events();
    if (gpud_device_error(GPUD_DEVICE_DISPLAY)) failed=-EIO;
    if (pending && event_ready) {
        PIEBootFramebufferEvent event=pending_event;
        unsigned int kind=pending;
        pending=event_ready=0;
        unsigned long long stamp=(uint64_t)((__uint128_t)event.timestamp*event_timebase.numer/event_timebase.denom);
        int error=normalize((kern_return_t)event.result);
        if (kind==COPY_CLIENT) {
            if (error==-ESTALE) {
                int refreshed=refresh_stale();
                if (refreshed!=-ESTALE) error=refreshed;
            }
            *update=(struct gpud_display_update){.kind=GPUD_DISPLAY_PRESENTED,.output_id=1,.cookie=pending_cookie,
                .sequence=event.sequence,.timestamp_ns=stamp,.generation=event.generation,
                .flags=GPUD_DISPLAY_PRESENT_COPY,.result=error};
            return 1;
        }
        pending=COPY_HUD; event_ready=1;
        return complete_hud();
    }
    if (failed) return failed;
    if (owned && hud_ready && gpud_display_service_owns() && gpud_hud_busy()) arm_hud_tick();
    if (hotplug) { update->kind=GPUD_DISPLAY_HOTPLUG; update->generation=hotplug; hotplug=0; return 1; }
    return 0;
}
int gpud_bootfb_close(void)
{
    gpud_loop_timer_cancel(GPUD_LOOP_DISPLAY,1); hud_timer=0;
    int error=gpud_bootfb_graphics(0);
    pending=event_ready=hud_ready=0;
    return error;
}
int gpud_bootfb_stop(void)
{
    int error=connection?gpud_bootfb_close():0;
    if (event_source) gpud_loop_remove(GPUD_LOOP_DISPLAY,notification);
    if (connection && IOConnectSetNotificationPort(connection,kPIEGfxEventQueue,MACH_PORT_NULL,0)) error=-EIO;
    if (event_mapping && IOConnectUnmapMemory64(connection,kPIEGfxEventQueue,mach_task_self(),event_mapping)) error=-EIO;
    if (notification) mach_port_mod_refs(mach_task_self(),notification,MACH_PORT_RIGHT_RECEIVE,-1);
    if (connection) { gpud_device_untrack(connection); if (IOServiceClose(connection)) error=-EIO; }
    free_frames();
    event_queue=NULL; event_mapping=0; notification=0; event_source=backpressure=0;
    connection=0; selected=copy_enabled=owned=pending=event_ready=0;
    memset(&info,0,sizeof(info)); last_sequence=hotplug=0;
    return error;
}
static int copy_planes(unsigned int first, struct gpud_display_plane *p, unsigned int *n)
{
    *n = 2;
    p[0]=(struct gpud_display_plane){.id=1,.output_count=1,.possible_outputs={1},.type=GPUD_DISPLAY_PLANE_PRIMARY,
        .format_count=1,.formats={{.fourcc=GPUD_DISPLAY_FOURCC_XRGB8888}},.flags=GPUD_DISPLAY_PLANE_CPU_READ,.min_scale=65536,.max_scale=65536,.min_alpha=65535,.max_alpha=65535,.max_width=mode.hdisplay,.max_height=mode.vdisplay,.name="copy"};
    p[1]=(struct gpud_display_plane){.id=2,.output_count=1,.possible_outputs={1},.type=GPUD_DISPLAY_PLANE_HUD,.zpos=1,
        .format_count=1,.formats={{.fourcc=GPUD_DISPLAY_FOURCC_ARGB8888}},.flags=GPUD_DISPLAY_PLANE_CAN_ALPHA|GPUD_DISPLAY_PLANE_RESERVED,
        .min_scale=65536,.max_scale=65536,.max_alpha=65535,
        .max_width=GPUD_HUD_WIDTH,.max_height=GPUD_HUD_HEIGHT,.name="copy-HUD"};
    if (first>2) return -EINVAL;
    if (first==1) p[0]=p[1];
    return 0;
}
static int copy_check(const struct gpud_display_plane_state *s, const unsigned int *p, unsigned int n)
{
    if (n != 1 || s->plane_id != 1 || s->output_id != 1 || s->format != GPUD_DISPLAY_FOURCC_XRGB8888 ||
        s->src_x || s->src_y || s->dst_x || s->dst_y || s->src_w != mode.hdisplay ||
        s->src_h != mode.vdisplay || s->dst_w != mode.hdisplay || s->dst_h != mode.vdisplay) return -EINVAL;
    struct gpud_surface info;
    return gpud_display_surface(p[0], &info) ? gpud_surface_lookup(p[0], &info) : 0;
}
static int copy_hud(unsigned int id,unsigned int index)
{
    if (id!=1 || index>1 || !hud_ready) return -EINVAL;
    if (delivering_hud) return GPUD_HUD_DEFERRED;
    if (scene_stale) return GPUD_HUD_DEFERRED;
    unsigned int previous=hud_index; hud_index=index;
    int error=submit_copy(COPY_HUD,0,0);
    if (error) hud_index=previous;
    return error==-EBUSY?GPUD_HUD_DEFERRED:error;
}

static int copy_check_state(const struct gpud_display_state *s,void **prepared)
{
    *prepared=NULL;
    if (!s->enabled || memcmp(&s->mode,&mode,sizeof(mode))) return -EINVAL;
    return copy_check(s->planes,s->ports,s->count);
}
static int copy_commit_state(const struct gpud_display_state *s,void *prepared)
{
    (void)prepared;
    int error=0;
    if (!hud_ready) {
        struct gpud_display_setting setting={.output_id=1,.enabled=1,.mode=mode};
        error=gpud_bootfb_modeset(&setting,s->ports,1);
    }
    struct gpud_display_setting setting={.output_id=1,.cookie=s->cookie};
    return error?error:gpud_bootfb_flip(&setting,s->ports[0],NULL);
}
static int copy_acquire(unsigned int flags) { (void)flags; return gpud_bootfb_graphics(1); }
static unsigned long long copy_generation(void) { return info.generation; }
const struct gpud_display_ops gpud_copy_display_ops = {
    .name = "copy", .generation=copy_generation, .outputs = gpud_bootfb_outputs, .planes = copy_planes,
    .check = copy_check_state, .commit = copy_commit_state, .hud_swap = copy_hud,
    .poll = gpud_bootfb_poll, .close = gpud_bootfb_close, .acquire = copy_acquire
};
