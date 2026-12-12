/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include <IOKit/IOKitLib.h>
#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <PIEBootFramebuffer.h>
#include "gpud_darwin.h"
#include "gpud_sunxide.h"
#include "gpud_hud.h"
#include "gpud_loop.h"
#include "gpud_platform_private.h"
#define SUNXIDE_LINGER 8U
#define SUNXIDE_BUSY_FRAMES 30U
#define SUNXIDE_OWNED_RETRIES 60U
enum { JOB_IDLE, JOB_QUEUED, JOB_SUBMITTING, JOB_ARMED };
struct job {
    unsigned int stage;
    struct gpud_sunxide_scene scene;
    uint64_t cookie, token;
    int result;
    unsigned int direct;
};
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t work = PTHREAD_COND_INITIALIZER;
static pthread_t worker;
static struct gpud_display_mode mode;
static PIEGfxDE33State kstate;
static mach_timebase_info_data_t timebase;
static void *irq;
static struct job job;
static struct gpud_surface cache[2];
static PIEGfxDE33Plane hud_plane;
static uint64_t generation, ownership, next_token, last_token, idle_since;
static uint64_t vblank_targets[3], last_vblank;
static uint32_t hud_revision, hud_submitted;
static unsigned int admitted, recovery, selected, started, owned, accepted, closing, stopping;
static unsigned int submitting, hud_hold, irq_on, released;
static int fault;
static unsigned int dirty, quiet;
static uint64_t abs_ns(uint64_t ticks)
{
    return timebase.denom?(uint64_t)((__uint128_t)ticks*timebase.numer/timebase.denom):0;
}
static int map_result(kern_return_t result)
{
    switch ((uint32_t)result) {
    case KERN_SUCCESS: return 0;
    case kIOReturnBusy: return -EBUSY;
    case kIOReturnTimeout: return -ETIMEDOUT;
    case kIOReturnBadArgument: return -EINVAL;
    case kIOReturnNotPermitted: return -EPERM;
    case kPIEBootFramebufferStale: return -ESTALE;
    default: return -EIO;
    }
}
static int get_state(PIEGfxDE33State *state)
{
    size_t size=sizeof(*state);
    memset(state,0,sizeof(*state));
    kern_return_t result=IOConnectCallStructMethod(gpud_display_connection(),kPIEGfxDE33GetState,NULL,0,state,&size);
    if (result || size!=sizeof(*state) || !gpud_sunxide_state_valid(state,generation)) return -EIO;
    return 0;
}
static void merge_state(const PIEGfxDE33State *s)
{
    if (s->frame<kstate.frame || s->applied<kstate.applied || s->retired<kstate.retired) return;
    kstate=*s;
    if (s->flags&kPIEGfxDE33StateFault) { if (!fault) fprintf(stderr,"pie-gpud: sunxide kernel reports a display fault\n"); fault=-EIO; }
    else if (selected && !(s->flags&kPIEGfxDE33StateOwned) && !fault) {
        fprintf(stderr,"pie-gpud: sunxide lost native ownership flags=%#x\n",s->flags); fault=-EIO;
    } else if (s->ownership!=ownership && !fault) {
        fprintf(stderr,"pie-gpud: sunxide ownership changed %llu to %llu\n",(unsigned long long)ownership,(unsigned long long)s->ownership);
        fault=-ESTALE;
    }
}
static void refresh_locked(int force)
{
    if (!selected || submitting || (!force && !__atomic_exchange_n(&dirty,0,__ATOMIC_ACQ_REL))) return;
    PIEGfxDE33State state;
    pthread_mutex_unlock(&lock);
    int error=get_state(&state);
    pthread_mutex_lock(&lock);
    if (error) { if (!fault) fprintf(stderr,"pie-gpud: sunxide DE33GetState result=%d\n",error); fault=error; return; }
    merge_state(&state);
}
static int hud_latched_locked(void)
{
    return hud_submitted==hud_revision && kstate.hudRetired>=hud_revision;
}
static uint64_t vblank_due(void)
{
    uint64_t due=0;
    for (unsigned int i=0;i<3;i++) if (vblank_targets[i] && (!due || vblank_targets[i]<due)) due=vblank_targets[i];
    return due;
}
static int want_irq_locked(void)
{
    return vblank_due() || job.stage!=JOB_IDLE || job.result || hud_revision!=hud_submitted ||
        (accepted && kstate.hudRetired<hud_revision) || last_token>kstate.retired || submitting;
}
static int irq_decision_locked(void)
{
    if (!irq || stopping || fault) return irq_on?-1:0;
    if (want_irq_locked()) { idle_since=0; quiet=0; return irq_on?0:1; }
    if (!irq_on) return 0;
    if (!idle_since) { idle_since=kstate.frame?kstate.frame:1; quiet=0; }
    return kstate.frame>=idle_since+SUNXIDE_LINGER?-1:0;
}
static void apply_irq(int decision)
{
    if (decision>0) { gpud_platform_irq_enable(irq); irq_on=1; }
    else if (decision<0) { gpud_platform_irq_disable(irq); irq_on=0; idle_since=0; quiet=0; }
}
static void interrupt(void *argument)
{
    (void)argument;
    __atomic_store_n(&dirty,1,__ATOMIC_RELEASE);
    pthread_mutex_lock(&lock);
    hud_hold=0;
    unsigned int wake=1;
    if (want_irq_locked()) quiet=0;
    else if (++quiet<SUNXIDE_LINGER) wake=0;
    pthread_cond_broadcast(&work);
    pthread_mutex_unlock(&lock);
    if (wake) gpud_loop_wake(GPUD_LOOP_DISPLAY,GPUD_WAKE_DISPLAY);
}
static void wait_frame_locked(void)
{
    uint64_t wait=2ULL*kPIEGfxDE33FrameNanoseconds;
    struct timespec relative={(time_t)(wait/1000000000ULL),(long)(wait%1000000000ULL)};
    pthread_cond_timedwait_relative_np(&work,&lock,&relative);
}
static int submit_locked(const PIEGfxDE33Plan *plan)
{
    PIEGfxDE33State state;
    for (unsigned int frames=0;;frames++) {
        size_t size=sizeof(state);
        memset(&state,0,sizeof(state));
        pthread_mutex_unlock(&lock);
        kern_return_t result=IOConnectCallStructMethod(gpud_display_connection(),kPIEGfxDE33Submit,plan,sizeof(*plan),&state,&size);
        int read=result?get_state(&state):0;
        pthread_mutex_lock(&lock);
        int error=map_result(result);
        if (!error && size==sizeof(state) && gpud_sunxide_state_valid(&state,generation)) merge_state(&state);
        else if (error && read) {
            if (!fault) fprintf(stderr,"pie-gpud: sunxide DE33GetState after a failed submit result=%d\n",read);
            fault=fault?fault:read;
        } else if (error) merge_state(&state);
        if (error!=-EBUSY || fault || stopping || frames>=SUNXIDE_BUSY_FRAMES) return error;
        wait_frame_locked();
    }
}
static void *run(void *argument)
{
    (void)argument;
    pthread_mutex_lock(&lock);
    while (!stopping) {
        unsigned int full=job.stage==JOB_QUEUED;
        unsigned int hud_only=!full && accepted && hud_revision!=hud_submitted && !hud_hold;
        if (fault || (!full && !hud_only)) { pthread_cond_wait(&work,&lock); continue; }
        uint64_t token=++next_token;
        uint32_t revision=hud_revision;
        PIEGfxDE33Plan plan;
        gpud_sunxide_plan(&job.scene,&hud_plane,token,generation,ownership,revision,!full,&plan);
        if (full) { job.stage=JOB_SUBMITTING; job.token=token; }
        submitting=1;
        int error=submit_locked(&plan);
        submitting=0;
        if (!error) {
            last_token=token; hud_submitted=revision; accepted=1;
            if (full) job.stage=JOB_ARMED;
        } else {
            fprintf(stderr,"pie-gpud: sunxide DE33Submit token=%llu hud_only=%u result=%d armed=%llu applied=%llu retired=%llu flags=%#x\n",
                (unsigned long long)token,!full,error,(unsigned long long)kstate.armed,(unsigned long long)kstate.applied,
                (unsigned long long)kstate.retired,kstate.flags);
            if (error==-EIO || error==-ESTALE || error==-EPERM)
                fault=fault?fault:error==-EPERM?-EIO:error;
            if (full) { job.stage=JOB_IDLE; job.result=error; }
            else hud_hold=1;
        }
        __atomic_store_n(&dirty,1,__ATOMIC_RELEASE);
        pthread_mutex_unlock(&lock);
        gpud_loop_wake(GPUD_LOOP_DISPLAY,GPUD_WAKE_DISPLAY);
        pthread_mutex_lock(&lock);
    }
    pthread_mutex_unlock(&lock);
    return NULL;
}
static int board_h700(void)
{
    io_registry_entry_t root=IORegistryEntryFromPath(kIOMainPortDefault,"IODeviceTree:/");
    if (!root) return 0;
    CFTypeRef value=IORegistryEntryCreateCFProperty(root,CFSTR("compatible"),kCFAllocatorDefault,0);
    IOObjectRelease(root);
    int found=0;
    if (value && CFGetTypeID(value)==CFDataGetTypeID()) {
        static const char wanted[]="allwinner,sun50i-h700";
        const char *data=(const char *)CFDataGetBytePtr(value);
        size_t length=(size_t)CFDataGetLength(value);
        for (size_t i=0;i<length;) {
            size_t n=strnlen(data+i,length-i);
            if (n==sizeof(wanted)-1 && !memcmp(data+i,wanted,n)) found=1;
            i+=n+1;
        }
    }
    if (value) CFRelease(value);
    return found;
}
int gpud_sunxide_admit(void)
{
    admitted=0;
    if (!board_h700()) return 0;
    io_service_t service=IOServiceGetMatchingService(kIOMainPortDefault,IOServiceMatching(kPIEGfxControllerClass));
    if (!service) return -ENODEV;
    io_connect_t client=0;
    kern_return_t opened=IOServiceOpen(service,mach_task_self(),kPIEGfxMetadataClient,&client);
    IOObjectRelease(service);
    if (opened) { fprintf(stderr,"pie-gpud: sunxide metadata open result=%#x; using Copy\n",opened); return -ENODEV; }
    PIEGfxInfoExtended info={0};
    PIEGfxBootMode boot={0};
    PIEGfxDE33State state={0};
    PIEGfxTarget target={0};
    struct gpud_display_mode checked;
    size_t size=sizeof(info);
    int error=0;
    if (IOConnectCallStructMethod(client,kPIEGfxGetInfoExtended,NULL,0,&info,&size) || size!=sizeof(info) ||
        gpud_sunxide_info(&info,&target)) error=-ENODEV;
    size=sizeof(boot);
    if (!error && (IOConnectCallStructMethod(client,kPIEGfxGetBootMode,NULL,0,&boot,&size) || size!=sizeof(boot) ||
        gpud_sunxide_mode(&boot,&checked))) error=-EINVAL;
    for (unsigned int i=0;!error;i++) {
        size=sizeof(state);
        if (IOConnectCallStructMethod(client,kPIEGfxDE33GetState,NULL,0,&state,&size) || size!=sizeof(state) ||
            !gpud_sunxide_state_valid(&state,boot.generation) || (state.flags&kPIEGfxDE33StateFault)) error=-EIO;
        else if (!(state.flags&kPIEGfxDE33StateOwned)) break;
        else if (i>=SUNXIDE_OWNED_RETRIES) error=-EBUSY;
        else usleep(50000);
    }
    IOServiceClose(client);
    fprintf(stderr,"pie-gpud: sunxide admission result=%d extensions=%#x conditions=%#x target_flags=%#x boot_flags=%#x connector=%u state_flags=%#x%s\n",
        error,info.extensions,info.conditions,target.flags,boot.flags,boot.connector,state.flags,error?"; using Copy":"");
    if (error) return error;
    admitted=1;
    return 1;
}
int gpud_sunxide_negotiate(unsigned int client)
{
    if (!admitted) return 0;
    PIEGfxInfoExtended info={0};
    PIEGfxTarget target={0};
    size_t size=sizeof(info);
    uint64_t wanted=kPIEGfxExtensionDE33,granted=0;
    uint32_t count=1;
    int error=0;
    if (IOConnectCallStructMethod(client,kPIEGfxGetInfoExtended,NULL,0,&info,&size) || size!=sizeof(info) ||
        gpud_sunxide_info(&info,&target)) error=-ENODEV;
    else if (IOConnectCallScalarMethod(client,kPIEGfxNegotiateExtensions,&wanted,1,&granted,&count) || count!=1 ||
        !(granted&kPIEGfxExtensionDE33)) error=-EPERM;
    fprintf(stderr,"pie-gpud: sunxide negotiate result=%d granted=%#llx\n",error,(unsigned long long)granted);
    if (error) { gpud_display_extended_target(NULL); return 78; }
    recovery=!!(info.conditions&kPIEGfxConditionConsoleRecovery);
    gpud_display_extended_target(&target);
    return 0;
}
int gpud_sunxide_recovery(void) { return recovery; }
static void reset_locked(void)
{
    memset(&job,0,sizeof(job)); memset(&hud_plane,0,sizeof(hud_plane)); memset(&kstate,0,sizeof(kstate));
    memset(vblank_targets,0,sizeof(vblank_targets));
    next_token=last_token=idle_since=last_vblank=0;
    hud_revision=hud_submitted=0;
    owned=accepted=closing=stopping=submitting=hud_hold=irq_on=quiet=0;
    fault=0; __atomic_store_n(&dirty,0,__ATOMIC_RELEASE);
}
int gpud_sunxide_start(void)
{
    if (!gpud_target_available(kPIEGfxTargetDE33) || !gpud_display_connection()) return -ENODEV;
    PIEGfxBootMode boot={0};
    struct gpud_display_mode checked;
    size_t size=sizeof(boot);
    if (IOConnectCallStructMethod(gpud_display_connection(),kPIEGfxGetBootMode,NULL,0,&boot,&size) || size!=sizeof(boot) ||
        gpud_sunxide_mode(&boot,&checked)) {
        fprintf(stderr,"pie-gpud: sunxide requires the checked 640x480 RGB boot mode\n");
        return -EINVAL;
    }
    if (mach_timebase_info(&timebase) || !timebase.denom) return -EIO;
    pthread_mutex_lock(&lock);
    reset_locked();
    generation=boot.generation;
    PIEGfxDE33State state;
    pthread_mutex_unlock(&lock);
    int error=get_state(&state);
    pthread_mutex_lock(&lock);
    if (!error && (!(state.flags&kPIEGfxDE33StateOwned) || (state.flags&kPIEGfxDE33StateFault))) error=-EIO;
    if (error) { pthread_mutex_unlock(&lock); fprintf(stderr,"pie-gpud: sunxide state result=%d flags=%#x\n",error,state.flags); return error; }
    kstate=state; ownership=state.ownership; mode=checked;
    next_token=state.armed>state.applied?state.armed:state.applied;
    pthread_mutex_unlock(&lock);
    irq=gpud_irq_attach_index(boot.interruptIndex,interrupt,NULL);
    if (!irq) { fprintf(stderr,"pie-gpud: sunxide LCD0 interrupt=%u unavailable\n",boot.interruptIndex); return -EIO; }
    if (pthread_create(&worker,NULL,run,NULL)) { gpud_platform_irq_detach(irq); irq=NULL; return -EIO; }
    pthread_mutex_lock(&lock);
    started=selected=1; released=0;
    pthread_mutex_unlock(&lock);
    fprintf(stderr,"pie-gpud: sunxide RGB-1 %ux%u refresh_ns=%u primary=UI6 overlay=UI7 HUD=UI8 interrupt=%u ownership=%llu\n",
        mode.hdisplay,mode.vdisplay,(unsigned int)kPIEGfxDE33FrameNanoseconds,boot.interruptIndex,(unsigned long long)ownership);
    return 0;
}
int gpud_sunxide_stop(void)
{
    pthread_mutex_lock(&lock);
    closing=stopping=1;
    pthread_cond_broadcast(&work);
    unsigned int joined=started;
    pthread_mutex_unlock(&lock);
    if (joined) pthread_join(worker,NULL);
    if (irq) { gpud_platform_irq_detach(irq); irq=NULL; }
    pthread_mutex_lock(&lock);
    started=selected=irq_on=0;
    memset(vblank_targets,0,sizeof(vblank_targets));
    int error=fault;
    if (job.stage==JOB_SUBMITTING || job.stage==JOB_ARMED || last_token>kstate.retired)
        fprintf(stderr,"pie-gpud: sunxide stop with token=%llu retired=%llu; ReleaseDisplay retires it\n",
            (unsigned long long)last_token,(unsigned long long)kstate.retired);
    pthread_mutex_unlock(&lock);
    return error;
}
void gpud_sunxide_retired(void)
{
    pthread_mutex_lock(&lock);
    for (unsigned int i=0;i<2;i++) {
        if (cache[i].handle) gpud_surface_release(cache[i].handle);
        memset(&cache[i],0,sizeof(cache[i]));
    }
    reset_locked();
    released=1;
    pthread_mutex_unlock(&lock);
}
static int pin_hud(unsigned int port, struct gpud_sunxide_source *source)
{
    struct gpud_surface info;
    int error=gpud_surface_lookup(port,&info);
    if (error) return error;
    struct gpud_surface *slot=NULL;
    pthread_mutex_lock(&lock);
    for (unsigned int i=0;i<2 && !slot;i++) if (cache[i].handle && cache[i].identity==info.identity) slot=&cache[i];
    if (slot) info=*slot;
    pthread_mutex_unlock(&lock);
    if (!slot) {
        error=gpud_surface_pin(port,&info);
        if (error) return error;
        pthread_mutex_lock(&lock);
        for (unsigned int i=0;i<2 && !slot;i++) if (!cache[i].handle) { cache[i]=info; slot=&cache[i]; }
        pthread_mutex_unlock(&lock);
        if (!slot) { gpud_surface_release(info.handle); return -ENOSPC; }
    }
    *source=(struct gpud_sunxide_source){.bus=info.bus,.length=info.length,.handle=gpud_surface_kernel_handle(info.handle),
        .width=info.width,.height=info.height,.pitch=info.pitch,.format=info.format};
    return 0;
}
static int sources(const struct gpud_display_state *s, struct gpud_sunxide_source *out)
{
    memset(out,0,2*sizeof(*out));
    if (s->count>2) return -EINVAL;
    for (unsigned int i=0;i<s->count;i++) {
        struct gpud_surface b;
        int error=gpud_display_surface(s->ports[i],&b);
        if (error) return error;
        out[i]=(struct gpud_sunxide_source){.bus=b.bus,.length=b.length,.handle=gpud_surface_kernel_handle(b.handle),
            .width=b.width,.height=b.height,.pitch=b.pitch,.format=b.format};
    }
    return 0;
}
static int sunxide_state(const struct gpud_display_state *s, int test_only)
{
    struct gpud_sunxide_source source[2];
    struct gpud_sunxide_scene scene;
    int error=sources(s,source);
    pthread_mutex_lock(&lock);
    if (!error) error=fault?fault:!selected || closing?-ENODEV:0;
    if (!error && !owned && !(s->flags&GPUD_DISPLAY_ALLOW_MODESET)) error=-EINVAL;
    if (!error) error=gpud_sunxide_check(s,&mode,source,&scene);
    if (!error && !test_only && (job.stage!=JOB_IDLE || job.result)) error=-EBUSY;
    unsigned int first=!error && !test_only && !owned;
    pthread_mutex_unlock(&lock);
    if (error || test_only) return error;
    PIEGfxDE33Plane hud={0};
    if (first) {
        unsigned int port=0,w=0,h=0;
        struct gpud_sunxide_source hud_source;
        error=gpud_hud_prepare(GPUD_SUNXIDE_OUTPUT,mode.hdisplay,mode.vdisplay,&port,&w,&h);
        if (!error) error=pin_hud(port,&hud_source);
        if (!error) error=gpud_sunxide_hud_plane(&hud_source,&mode,&hud);
        if (error) { fprintf(stderr,"pie-gpud: sunxide HUD plane result=%d\n",error); return error; }
    }
    pthread_mutex_lock(&lock);
    error=fault?fault:!selected || closing?-ENODEV:job.stage!=JOB_IDLE || job.result?-EBUSY:0;
    if (!error) {
        if (first) { hud_plane=hud; hud_revision=1; owned=1; }
        unsigned int direct=0;
        for (unsigned int i=0;i<s->count;i++)
            if (s->planes[i].plane_id==GPUD_SUNXIDE_PRIMARY) direct=!!(s->planes[i].flags&GPUD_DISPLAY_STATE_DIRECT);
        job=(struct job){.stage=JOB_QUEUED,.scene=scene,.cookie=s->cookie,.direct=direct};
        pthread_cond_broadcast(&work);
    }
    int decision=irq_decision_locked();
    pthread_mutex_unlock(&lock);
    apply_irq(decision);
    return error;
}
static int sunxide_check(const struct gpud_display_state *s, void **prepared)
{ *prepared=NULL; return sunxide_state(s,1); }
static int sunxide_commit(const struct gpud_display_state *s, void *prepared)
{ (void)prepared; return sunxide_state(s,0); }
static int sunxide_hud(unsigned int id, unsigned int index)
{
    unsigned int port,w,h;
    int error=gpud_hud_buffer(id,index,&port,&w,&h);
    if (error || id!=GPUD_SUNXIDE_OUTPUT) return error?error:-EINVAL;
    pthread_mutex_lock(&lock);
    error=fault?fault:!selected || closing || !accepted || submitting || job.stage==JOB_SUBMITTING ||
        last_token>kstate.applied || hud_revision!=hud_submitted?GPUD_HUD_DEFERRED:0;
    pthread_mutex_unlock(&lock);
    if (error) return error;
    struct gpud_sunxide_source source;
    PIEGfxDE33Plane plane;
    error=pin_hud(port,&source);
    if (!error) error=gpud_sunxide_hud_plane(&source,&mode,&plane);
    if (error) return error;
    pthread_mutex_lock(&lock);
    error=fault?fault:!selected || closing || submitting || job.stage==JOB_SUBMITTING?GPUD_HUD_DEFERRED:0;
    if (!error) {
        hud_plane=plane; hud_revision++; hud_hold=0;
        pthread_cond_broadcast(&work);
    }
    int decision=irq_decision_locked();
    pthread_mutex_unlock(&lock);
    apply_irq(decision);
    return error;
}
static int sunxide_poll(struct gpud_display_update *u)
{
    memset(u,0,sizeof(*u));
    pthread_mutex_lock(&lock);
    if (!selected) { pthread_mutex_unlock(&lock); return 0; }
    refresh_locked(0);
    int error=fault;
    if (!error && job.result) {
        *u=(struct gpud_display_update){.kind=GPUD_DISPLAY_PRESENTED,.output_id=GPUD_SUNXIDE_OUTPUT,.cookie=job.cookie,
            .sequence=kstate.frame,.timestamp_ns=gpud_loop_now(),.generation=1,.result=job.result};
        memset(&job,0,sizeof(job));
    } else if (!error && job.stage==JOB_ARMED && kstate.applied>=job.token) {
        *u=(struct gpud_display_update){.kind=GPUD_DISPLAY_PRESENTED,.output_id=GPUD_SUNXIDE_OUTPUT,.cookie=job.cookie,
            .sequence=kstate.appliedFrame,.timestamp_ns=gpud_sunxide_present_time(&kstate,abs_ns(kstate.frameTime)),
            .generation=1,.direct=job.direct,.token=job.token};
        memset(&job,0,sizeof(job));
    } else if (!error && vblank_due() && kstate.frame>=vblank_due() && kstate.frame!=last_vblank) {
        last_vblank=kstate.frame;
        *u=(struct gpud_display_update){.kind=GPUD_DISPLAY_VBLANK,.output_id=GPUD_SUNXIDE_OUTPUT,
            .sequence=kstate.frame,.timestamp_ns=abs_ns(kstate.frameTime),.generation=1};
    }
    if (u->kind) u->hud_latched=hud_latched_locked();
    int decision=error?0:irq_decision_locked();
    pthread_mutex_unlock(&lock);
    apply_irq(decision);
    return error?error:u->kind!=0;
}
static int sunxide_vblank(unsigned int id, unsigned long long *sequence, unsigned long long *timestamp, unsigned long long *refresh)
{
    if (id!=GPUD_SUNXIDE_OUTPUT) return -ENOENT;
    pthread_mutex_lock(&lock);
    if (!irq_on) refresh_locked(1);
    else refresh_locked(0);
    int error=fault;
    *sequence=kstate.frame; *timestamp=abs_ns(kstate.frameTime); *refresh=kPIEGfxDE33FrameNanoseconds;
    pthread_mutex_unlock(&lock);
    return error;
}
static int sunxide_vblank_arm(unsigned int id, unsigned long long target, unsigned int source)
{
    if (id!=GPUD_SUNXIDE_OUTPUT || source>=3) return -EINVAL;
    pthread_mutex_lock(&lock);
    if (target && !irq_on) refresh_locked(1);
    vblank_targets[source]=target;
    unsigned int wake=target && kstate.frame>=target;
    int decision=irq_decision_locked();
    pthread_mutex_unlock(&lock);
    apply_irq(decision);
    if (wake) gpud_loop_wake(GPUD_LOOP_DISPLAY,GPUD_WAKE_DISPLAY);
    return 0;
}
static int sunxide_retired_token(unsigned long long token)
{
    pthread_mutex_lock(&lock);
    int done=released || (!fault && kstate.retired>=token);
    pthread_mutex_unlock(&lock);
    return done;
}
static void sunxide_stats(struct gpud_display_stats *out)
{
    pthread_mutex_lock(&lock);
    if (selected && !fault) refresh_locked(!irq_on);
    out->underflows=kstate.underflows; out->missed_windows=kstate.missedWindows;
    out->spurious_interrupts=kstate.spurious; out->retiring=kstate.retiring;
    pthread_mutex_unlock(&lock);
}
static int sunxide_outputs(unsigned int index, struct gpud_display_output *output, unsigned int *count, unsigned long long *generation_out)
{
    memset(output,0,sizeof(*output));
    *count=1; *generation_out=1;
    if (index) return -ENOENT;
    gpud_sunxide_output(&mode,output);
    return 0;
}
static int sunxide_acquire(unsigned int flags) { (void)flags; return gpud_set_graphics(1); }
static unsigned long long sunxide_generation(void) { return 1; }
static int sunxide_close(void) { return 0; }
const struct gpud_display_ops gpud_sunxide_display_ops = {
    .name="sunxide", .generation=sunxide_generation, .outputs=sunxide_outputs, .planes=gpud_sunxide_planes,
    .check=sunxide_check, .commit=sunxide_commit, .hud_swap=sunxide_hud, .poll=sunxide_poll, .close=sunxide_close,
    .vblank=sunxide_vblank, .vblank_arm=sunxide_vblank_arm, .acquire=sunxide_acquire, .retired=sunxide_retired_token,
    .stats=sunxide_stats
};
