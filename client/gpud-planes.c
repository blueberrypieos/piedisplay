/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <IOSurface/IOSurfaceTimeline.h>
#include "display_ipc.h"
#include "gpud_scanout.h"
#include "gpud_display_acceptance.h"
#include "gpud_display_metrics.h"
static uint64_t now_ns(void)
{
    struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t);
    return (uint64_t)t.tv_sec*1000000000ULL+t.tv_nsec;
}
int main(int argc,char **argv)
{
    unsigned int seconds=10,hud=0,direct=0,overlay_requested=0,scale=0,acceptance=0,info=0,protocol=0,allow_unrecovered=0,hold=0,headless=0,unavailable=0,fences=0;
    for (int i=1;i<argc;i++) {
        if (!strcmp(argv[i],"--hud")) hud=1;
        else if (!strcmp(argv[i],"--direct")) direct=1;
        else if (!strcmp(argv[i],"--overlay")) overlay_requested=1;
        else if (!strcmp(argv[i],"--scale")) scale=1;
        else if (!strcmp(argv[i],"--allow-unrecovered")) allow_unrecovered=1;
        else if (!strcmp(argv[i],"--fences")) fences=1;
        else if (!strcmp(argv[i],"absent")) continue;
        else if (!strcmp(argv[i],"--hold")) hold=1;
        else if (!strcmp(argv[i],"info")) info=1;
        else if (!strcmp(argv[i],"protocol")) protocol=1;
        else if (!strcmp(argv[i],"headless")) { headless=1; info=1; }
        else if (!strcmp(argv[i],"unavailable")) { unavailable=1; info=1; }
        else if (!strcmp(argv[i],"--seconds") && i+1<argc) { char *end; unsigned long n=strtoul(argv[++i],&end,10); if (*end || !n || n>3600) return 64; seconds=(unsigned int)n; }
        else if (!strcmp(argv[i],"--acceptance")) { seconds=600; hud=1; acceptance=1; }
        else if (!strcmp(argv[i],"flip")) continue;
        else { char *end; unsigned long n=strtoul(argv[i],&end,10); if (*end || !n || n>3600) return 64; seconds=(unsigned int)n; }
    }
    if (acceptance) seconds=600;
    struct display_client c; union display_reply reply; struct gpud_display_request r;
    int error=display_open(&c);
    if (argc==2 && !strcmp(argv[1],"absent")) { if (!error) display_close(&c); return error?0:1; }
    if (error) return 1;
    display_request(&r,GPUD_DISPLAY_HELLO); error=display_call(&c,&r,&reply);
    if (error) { display_close(&c); return 1; }
    uint64_t caps=reply.base.capabilities;
    unsigned int recovery=reply.base.recovery;
    if (error) { display_close(&c); return 1; }
    printf("Hello version=%u available=%u recovery=%u capabilities=%llu\n",GPUD_DISPLAY_VERSION,
        !!(caps&GPUD_DISPLAY_CAP_AVAILABLE),recovery,(unsigned long long)caps);
    if (protocol) {
        display_request(&r,GPUD_DISPLAY_HELLO); r.version=2;
        error=display_call(&c,&r,&reply);
        if (error!=GPUD_DISPLAY_EVERSION) { display_close(&c); return 1; }
        display_request(&r,GPUD_DISPLAY_HELLO); r.data.hud.enabled=1;
        error=display_call(&c,&r,&reply); display_close(&c);
        printf("display protocol checks result=%d expected=%u\n",error,GPUD_DISPLAY_EINVAL);
        return error==GPUD_DISPLAY_EINVAL?0:1;
    }
    if (unavailable) { display_close(&c); return caps&GPUD_DISPLAY_CAP_AVAILABLE?1:0; }
    if (!(caps&GPUD_DISPLAY_CAP_AVAILABLE)) { display_close(&c); return info?0:1; }
    if (acceptance && ((caps&(GPUD_DISPLAY_CAP_VBLANK|GPUD_DISPLAY_CAP_HUD))!=(GPUD_DISPLAY_CAP_VBLANK|GPUD_DISPLAY_CAP_HUD))) {
        fprintf(stderr,"acceptance requires hardware vblank and HUD\n"); display_close(&c); return 1;
    }
    display_request(&r,GPUD_DISPLAY_GET_RESOURCES); r.data.resources.count=GPUD_DISPLAY_MAX_PLANES;
    error=display_call(&c,&r,&reply); if (error) { display_close(&c); return 1; }
    c.generation=reply.base.generation;
    struct gpud_display_resources_reply resources=reply.resources;
    if (resources.output_count>GPUD_DISPLAY_MAX_OUTPUTS) { display_close(&c); return 1; }
    struct gpud_display_plane planes[GPUD_DISPLAY_MAX_OUTPUTS*GPUD_DISPLAY_MAX_PLANES];
    unsigned int plane_count=0;
    for (;;) {
        if (reply.resources.count>GPUD_DISPLAY_MAX_PLANES || plane_count+reply.resources.count>GPUD_DISPLAY_MAX_OUTPUTS*GPUD_DISPLAY_MAX_PLANES) {
            display_close(&c); return 1;
        }
        for (unsigned int j=0;j<reply.resources.count;j++) if (reply.resources.planes[j].output_count>GPUD_DISPLAY_MAX_OUTPUTS) { display_close(&c); return 1; }
        memcpy(planes+plane_count,reply.resources.planes,reply.resources.count*sizeof(planes[0])); plane_count+=reply.resources.count;
        if (reply.resources.next>=reply.resources.plane_count) break;
        unsigned int next=reply.resources.next;
        display_request(&r,GPUD_DISPLAY_GET_RESOURCES); r.data.resources.first=next; r.data.resources.count=GPUD_DISPLAY_MAX_PLANES;
        if (display_call(&c,&r,&reply)) { display_close(&c); return 1; }
    }
    struct gpud_display_output output={0}; unsigned int plane=0,overlay=0,connected=0;
    for (unsigned int i=0;i<resources.output_count;i++) {
        display_request(&r,GPUD_DISPLAY_GET_OUTPUT); r.data.output.id=resources.outputs[i];
        if (display_call(&c,&r,&reply) || reply.output.output.connection!=1 || !reply.output.output.mode_count) continue;
        output=reply.output.output; connected++;
        if (info) printf("output=%u name=%s modes=%u\n",output.id,output.name,output.mode_count);
        for (unsigned int j=0;j<plane_count;j++) if (planes[j].type==GPUD_DISPLAY_PLANE_PRIMARY)
            for (unsigned int k=0;k<planes[j].output_count;k++)
                if (planes[j].possible_outputs[k]==output.id) plane=planes[j].id;
        if (plane && !info) break;
    }
    if (info) { display_close(&c); return headless && connected?1:0; }
    if (!plane) { display_close(&c); return 1; }
    for (unsigned int j=0;j<plane_count;j++) if (planes[j].type==GPUD_DISPLAY_PLANE_OVERLAY)
        for (unsigned int k=0;k<planes[j].output_count;k++) if (planes[j].possible_outputs[k]==output.id) overlay=planes[j].id;
    if (overlay_requested && !overlay) printf("overlay=unavailable primary test continues\n");
    if (!overlay_requested) overlay=0;
    display_request(&r,GPUD_DISPLAY_ACQUIRE); r.ports[0].name=c.events;
    if (!recovery && allow_unrecovered) r.flags=GPUD_DISPLAY_ALLOW_UNRECOVERED;
    error=display_call(&c,&r,&reply); if (error) { display_close(&c); return 1; }
    struct gpud_display_mode mode=output.enabled?output.current_mode:output.modes[0];
    IOSurfaceRef surfaces[3]={0}; mach_port_t ports[3]={0}; unsigned int buffers[3]={0};
    unsigned int width=scale?mode.hdisplay/2:mode.hdisplay,height=scale?mode.vdisplay/2:mode.vdisplay;
    for (unsigned int i=0;i<(overlay?3U:2U);i++) {
        unsigned int w=i==2?mode.hdisplay/4:width,h=i==2?mode.vdisplay/4:height;
        surfaces[i]=(caps&GPUD_DISPLAY_CAP_COPY)?gpud_copy_create(w,h,i==2?0x41523234U:0x58523234U):
            gpud_scanout_create(w,h,i==2?0x41523234U:0x58523234U);
        if (!surfaces[i]) { error=-1; break; }
        if (IOSurfaceLock(surfaces[i],0,NULL)) { error=-1; break; }
        uint32_t *pixels=IOSurfaceGetBaseAddress(surfaces[i]); size_t count=IOSurfaceGetBytesPerRow(surfaces[i])*h/4;
        for (size_t j=0;j<count;j++) pixels[j]=i==2?0xc0406020U:i?0x00304070U:0x00704030U;
        if (IOSurfaceUnlock(surfaces[i],0,NULL)) { error=-1; break; }
        ports[i]=IOSurfaceCreateMachPort(surfaces[i]);
        display_request(&r,GPUD_DISPLAY_BUFFER_IMPORT); r.ports[1].name=ports[i];
        r.data.layout=(struct gpud_display_buffer_layout){.width=w,.height=h,
            .fourcc=i==2?GPUD_DISPLAY_FOURCC_ARGB8888:GPUD_DISPLAY_FOURCC_XRGB8888,.plane_count=1,.pitches={(uint32_t)IOSurfaceGetBytesPerRow(surfaces[i])}};
        error=display_call(&c,&r,&reply); if (error) break; buffers[i]=reply.buffer.handle;
    }
    IOSurfaceTimelineRef acquire=NULL,release=NULL; mach_port_t acquire_port=0,release_port=0;
    if (!error && fences) {
        acquire=IOSurfaceTimelineCreate(0); release=IOSurfaceTimelineCreate(0);
        if (acquire) acquire_port=IOSurfaceTimelineCreateMachPort(acquire);
        if (release) release_port=IOSurfaceTimelineCreateMachPort(release);
        if (!MACH_PORT_VALID(acquire_port) || !MACH_PORT_VALID(release_port)) error=-1;
    }
    if (!error && hud) { display_request(&r,GPUD_DISPLAY_HUD_SET); r.data.hud.enabled=1; error=display_call(&c,&r,&reply); }
    struct gpud_display_stats initial={0};
    display_request(&r,GPUD_DISPLAY_GET_STATS);
    if (!error) { error=display_call(&c,&r,&reply); if (!error) initial=reply.stats.stats; }
    uint64_t started=now_ns();
    struct gpud_display_acceptance monitor;
    gpud_acceptance_start(&monitor,started,initial.hud_swaps,initial.hud_failures);
    uint64_t until=started+(uint64_t)seconds*1000000000ULL,frames=0,last=0,missed=0,busy=0,next_hud_check=started;
    int hud_result=0;
    while (!error && now_ns()<until) {
        display_request(&r,GPUD_DISPLAY_ATOMIC); r.flags=frames?0:GPUD_DISPLAY_ALLOW_MODESET;
        r.data.atomic=(struct gpud_display_atomic){.output_id=output.id,.enabled=1,.mode=mode,.plane_count=1,.cookie=frames+1};
        r.data.atomic.planes[0]=(struct gpud_display_atomic_plane){.plane_id=plane,.buffer=buffers[frames&1],.alpha=65535,
            .src_w=width,.src_h=height,.dst_w=mode.hdisplay,.dst_h=mode.vdisplay,.flags=direct?GPUD_DISPLAY_STATE_DIRECT:0};
        if (overlay) {
            r.data.atomic.plane_count=2;
            r.data.atomic.planes[1]=(struct gpud_display_atomic_plane){.plane_id=overlay,.buffer=buffers[2],.alpha=65535,
                .src_w=mode.hdisplay/4,.src_h=mode.vdisplay/4,.dst_w=mode.hdisplay/4,.dst_h=mode.vdisplay/4,
                .dst_x=mode.hdisplay/4,.dst_y=mode.vdisplay/4};
        }
        if (acceptance && frames) r.data.atomic.target_sequence=last+1;
        if (fences) {
            if (IOSurfaceTimelineAddPending(acquire,frames+1)) { error=-1; break; }
            r.data.atomic.planes[0].acquire_value=frames+1; r.ports[GPUD_DISPLAY_ACQUIRE_PORT].name=acquire_port;
            r.data.atomic.release_value=frames+1; r.ports[GPUD_DISPLAY_RELEASE_PORT].name=release_port;
        }
        if (!frames) {
            r.flags|=GPUD_DISPLAY_TEST_ONLY; error=display_call(&c,&r,&reply); r.flags&=~GPUD_DISPLAY_TEST_ONLY;
            if (error || (fences && IOSurfaceTimelineGetPendingValue(release))) { error=error?error:-1; break; }
        }
        error=display_call(&c,&r,&reply); if (error==GPUD_DISPLAY_EBUSY) busy++;
        if (error) break;
        if (fences && IOSurfaceTimelineSignal(acquire,frames+1)) { error=-1; break; }
        struct gpud_display_event e; int received;
        do { received=display_event(&c,&e,5000); } while (received>0 && e.kind!=GPUD_DISPLAY_PRESENTED && e.kind!=GPUD_DISPLAY_DISCARDED && e.kind!=GPUD_DISPLAY_REVOKED);
        if (received<=0 || e.kind!=GPUD_DISPLAY_PRESENTED || e.result || e.output_id!=output.id || e.cookie!=frames+1 ||
            ((caps&GPUD_DISPLAY_CAP_VBLANK) && (!e.sequence || (last && e.sequence<=last)))) { error=received<0?received:-1; break; }
        missed+=gpud_display_sequence_misses(last,e.sequence,e.flags);
        last=e.sequence; frames++;
        if (acceptance && frames==1) {
            started=now_ns(); until=started+600000000000ULL;
            gpud_acceptance_start(&monitor,started,initial.hud_swaps,initial.hud_failures); next_hud_check=started;
        }
        if (acceptance && (busy || missed || (e.flags&GPUD_DISPLAY_PRESENT_TARGET_MISSED))) { error=-1; break; }
        if (acceptance && now_ns()>=next_hud_check) {
            display_request(&r,GPUD_DISPLAY_GET_STATS); error=display_call(&c,&r,&reply); if (error) break;
            struct gpud_display_stats current=reply.stats.stats;
            display_request(&r,GPUD_DISPLAY_HUD_GET); error=display_call(&c,&r,&reply); if (error) break;
            uint64_t now=now_ns();
            hud_result=gpud_acceptance_observe(&monitor,now,current.hud_swaps,current.hud_failures,reply.hud.enabled,reply.hud.visible);
            if (hud_result<0) { error=-1; break; }
            if (hud_result>0 && now<until) {
                gpud_acceptance_toggle(&monitor,now);
                display_request(&r,GPUD_DISPLAY_HUD_SET); r.data.hud.enabled=monitor.desired;
                error=display_call(&c,&r,&reply); if (error) break;
            }
            next_hud_check=monitor.pending?now+16666667ULL:monitor.next_toggle;
        }
        if (hold) {
            printf("holding display session=%llu\n",(unsigned long long)c.session_id); fflush(stdout);
            uint64_t now;
            while (!error && (now=now_ns())<until) {
                uint64_t left=(until-now+999999)/1000000;
                int status=display_event(&c,&e,(unsigned int)(left>1000?1000:left));
                if (status<0) error=status;
                else if (status>0 && e.kind==GPUD_DISPLAY_REVOKED) error=e.result?e.result:-ECONNRESET;
            }
            break;
        }
    }
    printf("gpud-planes: seconds=%u commits=%llu EBUSY=%llu missed_sequences=%llu result=%d\n",seconds,
        (unsigned long long)frames,(unsigned long long)busy,(unsigned long long)missed,error);
    display_request(&r,GPUD_DISPLAY_GET_STATS);
    int stats_result=display_call(&c,&r,&reply);
    if (!stats_result) printf("HUD swaps=%llu failures=%llu deferrals=%llu latch_latency_ns=%llu max_latch_latency_ns=%llu\n",
        (unsigned long long)(reply.stats.stats.hud_swaps-initial.hud_swaps),
        (unsigned long long)(reply.stats.stats.hud_failures-initial.hud_failures),
        (unsigned long long)(reply.stats.stats.hud_deferrals-initial.hud_deferrals),
        (unsigned long long)gpud_display_latency_mean(&initial,&reply.stats.stats),
        (unsigned long long)(reply.stats.stats.presented>initial.presented?reply.stats.stats.max_latch_latency_ns:0));
    if (!stats_result) printf("display underflows=%llu missed_windows=%llu spurious_interrupts=%llu retiring=%llu\n",
        (unsigned long long)(reply.stats.stats.underflows-initial.underflows),
        (unsigned long long)(reply.stats.stats.missed_windows-initial.missed_windows),
        (unsigned long long)(reply.stats.stats.spurious_interrupts-initial.spurious_interrupts),
        (unsigned long long)reply.stats.stats.retiring);
    struct gpud_display_stats final_stats=reply.stats.stats;
    if (acceptance) {
        if (!stats_result && !error) {
            display_request(&r,GPUD_DISPLAY_HUD_GET); error=display_call(&c,&r,&reply);
            if (!error) {
                hud_result=gpud_acceptance_observe(&monitor,now_ns(),final_stats.hud_swaps,final_stats.hud_failures,reply.hud.enabled,reply.hud.visible);
                if (hud_result>=0) hud_result=gpud_acceptance_finish(&monitor,now_ns());
            }
        }
        if (hud_result<0) error=-1;
        printf("acceptance HUD show_latches=%u hide_latches=%u result=%s\n",monitor.shown,monitor.hidden,(error || stats_result) && hud_result>=0?"request or presentation failed":gpud_acceptance_reason(hud_result));
    }
    display_request(&r,GPUD_DISPLAY_RELEASE); int released=display_call(&c,&r,&reply);
    if (!released && fences && release && frames && IOSurfaceTimelineWait(release,frames,0,0)) error=-1;
    if (acquire_port) mach_port_deallocate(mach_task_self(),acquire_port);
    if (release_port) mach_port_deallocate(mach_task_self(),release_port);
    if (acquire) CFRelease(acquire);
    if (release) CFRelease(release);
    for (unsigned int i=0;i<3;i++) { if (ports[i]) mach_port_deallocate(mach_task_self(),ports[i]); if (surfaces[i]) CFRelease(surfaces[i]); }
    display_close(&c);
    return error || released || stats_result || busy || missed?1:0;
}
