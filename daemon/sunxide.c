/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include <IOKit/IOKitLib.h>
#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdio.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <PIEBootFramebuffer.h>
#include "gpud_darwin.h"
#include "gpud_sunxide.h"
#include "gpud_hud.h"
#include "gpud_loop.h"
#include "gpud_platform_private.h"
#define GPUD_SUNXIDE_OUTPUT 1U
#define GPUD_SUNXIDE_PRIMARY 1U
#define GPUD_SUNXIDE_OVERLAY 2U
struct gpud_sunxide_source {
    uint64_t bus, length;
    uint32_t handle, width, height, pitch, format;
};
struct gpud_sunxide_scene {
    PIEGfxDE33Plane planes[kPIEGfxOVLPlaneHUD];
};
struct plane_board {
    const char *compatible, *name, *output, *planes[kPIEGfxOVLPlaneCount];
    const char *boot_text, *layout_text, *irq_text, *submit_text, *state_text;
    unsigned int soc, target, extension, submit, get_state;
    unsigned int plan_size, state_size, version, hud, width, height, pitch, frame_ns, mode_flags;
    uint64_t dma_end;
    int (*qualified)(const PIEGfxBootMode *);
};
static const struct plane_board boards[]={
    {
        .compatible="allwinner,sun50i-h700", .name="sunxide", .output="RGB-1", .planes={"UI6","UI7","UI8"},
        .boot_text="640x480 RGB", .layout_text="primary=UI6 overlay=UI7 HUD=UI8", .irq_text="LCD0 interrupt",
        .submit_text="DE33Submit", .state_text="DE33GetState",
        .soc=kPIEGfxSoCH700, .target=kPIEGfxTargetDE33, .extension=kPIEGfxExtensionDE33,
        .submit=kPIEGfxDE33Submit, .get_state=kPIEGfxDE33GetState,
        .plan_size=sizeof(PIEGfxDE33Plan), .state_size=sizeof(PIEGfxDE33State), .version=kPIEGfxDE33Version,
        .hud=kPIEGfxDE33PlaneHUD, .width=kPIEGfxDE33Width, .height=kPIEGfxDE33Height, .pitch=kPIEGfxDE33MaxPitch,
        .frame_ns=kPIEGfxDE33FrameNanoseconds, .mode_flags=1U|4U, .dma_end=0x80000000ULL, .qualified=PIEGfxDE33BootModeQualified,
    },
    {
        .compatible="lenovo,quigon", .name="mtkovl", .output="eDP-1", .planes={"L0","L1","L2","L3"},
        .boot_text="1920x1200", .layout_text="primary=L0 overlay=L1,L2 HUD=L3", .irq_text="interrupt",
        .submit_text="OVLSubmit", .state_text="OVLGetState",
        .soc=kPIEGfxSoCMT8189, .target=kPIEGfxTargetOVL, .extension=kPIEGfxExtensionOVL,
        .submit=kPIEGfxOVLSubmit, .get_state=kPIEGfxOVLGetState,
        .plan_size=sizeof(PIEGfxOVLPlan), .state_size=sizeof(PIEGfxOVLState), .version=kPIEGfxOVLVersion,
        .hud=kPIEGfxOVLPlaneHUD, .width=kPIEGfxOVLWidth, .height=kPIEGfxOVLHeight, .pitch=kPIEGfxOVLMaxPitch,
        .frame_ns=kPIEGfxOVLFrameNanoseconds, .dma_end=0x100000000ULL, .qualified=PIEGfxOVLBootModeQualified,
    },
};
static const struct plane_board *board=&boards[0];
_Static_assert(offsetof(PIEGfxOVLPlan,planes)==offsetof(PIEGfxDE33Plan,planes), "plane array offset");
_Static_assert(sizeof(PIEGfxDE33Plan)==offsetof(PIEGfxOVLPlan,planes[kPIEGfxDE33PlaneCount]), "DE33 plan size");
static int gpud_sunxide_mode(const PIEGfxBootMode *b, struct gpud_display_mode *m)
{
    memset(m,0,sizeof(*m));
    const PIEGfxDisplayAxis *h=&b->horizontal,*v=&b->vertical;
    if (b->version!=kPIEGfxABIVersion || b->size!=sizeof(*b) ||
        b->flags!=(kPIEGfxBootModeNoIOMMU|kPIEGfxBootModeCheckedTiming) || b->reserved ||
        b->regionIndex>=256 || b->interruptIndex>=128 || !b->generation ||
        !board->qualified(b)) return -EINVAL;
    m->clock=(uint32_t)(b->pixelClockHz/1000);
    m->hdisplay=h->active; m->hsync_start=h->active+h->frontPorch;
    m->hsync_end=m->hsync_start+h->sync; m->htotal=m->hsync_end+h->backPorch;
    m->vdisplay=v->active; m->vsync_start=v->active+v->frontPorch;
    m->vsync_end=m->vsync_start+v->sync; m->vtotal=m->vsync_end+v->backPorch;
    uint64_t frame=(uint64_t)m->htotal*m->vtotal;
    m->vrefresh=(uint32_t)((b->pixelClockHz+frame/2)/frame);
    if (frame*1000000ULL/m->clock!=board->frame_ns) { memset(m,0,sizeof(*m)); return -EINVAL; }
    m->type=GPUD_DISPLAY_MODE_PREFERRED; m->flags=board->mode_flags;
    snprintf(m->name,sizeof(m->name),"%ux%u",m->hdisplay,m->vdisplay);
    return 0;
}
static int gpud_sunxide_info(const PIEGfxInfoExtended *info, PIEGfxTarget *out)
{
    memset(out,0,sizeof(*out));
    const uint32_t ready=kPIEGfxTargetAvailable|kPIEGfxTargetRetirementReady|kPIEGfxTargetReachVerified;
    if (info->version!=kPIEGfxInfoExtendedVersion || info->size!=sizeof(*info) || info->soc!=board->soc ||
        info->targetCount>kPIEGfxExtendedTargetCount || !(info->extensions&board->extension) ||
        !(info->conditions&kPIEGfxConditionConsoleRecovery)) return -ENODEV;
    int found=-ENODEV;
    unsigned int seen=0;
    for (unsigned int i=0;i<info->targetCount;i++) {
        const PIEGfxTarget *t=&info->targets[i];
        if (t->device!=board->target) continue;
        if (seen++) { memset(out,0,sizeof(*out)); return -EINVAL; }
        found=t->roles==kPIEGfxRoleDisplay && (t->flags&ready)==ready && t->dmaAddressMask==board->dma_end-1U &&
            t->coherency==kPIEGfxNoncoherent ? 0 : -ENODEV;
        if (!found) *out=*t;
    }
    return found;
}
static int gpud_sunxide_state_valid(const PIEGfxDE33State *s, uint64_t generation)
{
    return s->version==board->version && s->size==board->state_size && s->generation==generation &&
        s->frameNanoseconds==board->frame_ns && s->applied>=s->retired;
}
static int source_plane(const struct gpud_display_plane_state *p, const struct gpud_sunxide_source *b, PIEGfxDE33Plane *out)
{
    memset(out,0,sizeof(*out));
    if (!b->handle || !b->bus || b->format!=p->format || b->pitch%4 || b->pitch>board->pitch ||
        !p->src_w || !p->src_h || p->src_w!=p->dst_w || p->src_h!=p->dst_h ||
        p->src_x>b->width || p->src_w>b->width-p->src_x || p->src_y>b->height || p->src_h>b->height-p->src_y ||
        (uint64_t)p->src_w*4U>b->pitch || p->dst_x<0 || p->dst_y<0 ||
        (uint64_t)p->dst_x+p->dst_w>board->width || (uint64_t)p->dst_y+p->dst_h>board->height) return -EINVAL;
    uint64_t offset=(uint64_t)p->src_y*b->pitch+(uint64_t)p->src_x*4U;
    uint64_t end=offset+(uint64_t)b->pitch*(p->src_h-1U)+(uint64_t)p->src_w*4U;
    if (end>b->length || b->bus<0x40000000ULL || b->bus>=board->dma_end ||
        end>board->dma_end-b->bus) return -EINVAL;
    *out=(PIEGfxDE33Plane){.flags=kPIEGfxDE33PlaneEnabled,.handle=b->handle,.offset=offset,.pitch=b->pitch,
        .format=p->format,.width=p->src_w,.height=p->src_h,.x=(uint32_t)p->dst_x,.y=(uint32_t)p->dst_y};
    return 0;
}
static int gpud_sunxide_check(const struct gpud_display_state *s, const struct gpud_display_mode *mode,
    const struct gpud_sunxide_source *sources, struct gpud_sunxide_scene *scene)
{
    memset(scene,0,sizeof(*scene));
    if (s->output_id!=GPUD_SUNXIDE_OUTPUT || s->enabled!=1 || !s->count || s->count>board->hud ||
        memcmp(&s->mode,mode,sizeof(*mode))) return -EINVAL;
    unsigned int seen=0;
    for (unsigned int i=0;i<s->count;i++) {
        const struct gpud_display_plane_state *p=&s->planes[i];
        unsigned int slot=p->plane_id-GPUD_SUNXIDE_PRIMARY;
        if (slot>=board->hud || (seen&(1U<<slot)) || p->output_id!=GPUD_SUNXIDE_OUTPUT ||
            (p->flags&~GPUD_DISPLAY_STATE_DIRECT) || p->alpha!=65535) goto fail;
        if (slot==0 && (p->format!=GPUD_DISPLAY_FOURCC_XRGB8888 || p->dst_x || p->dst_y ||
            p->dst_w!=board->width || p->dst_h!=board->height)) goto fail;
        if (slot && p->format!=GPUD_DISPLAY_FOURCC_XRGB8888 && p->format!=GPUD_DISPLAY_FOURCC_ARGB8888) goto fail;
        if (source_plane(p,&sources[i],&scene->planes[slot])) goto fail;
        seen|=1U<<slot;
    }
    if (seen&1U) return 0;
fail:
    memset(scene,0,sizeof(*scene));
    return -EINVAL;
}
static int gpud_sunxide_hud_plane(const struct gpud_sunxide_source *b, const struct gpud_display_mode *mode, PIEGfxDE33Plane *out)
{
    struct gpud_display_plane_state p={.plane_id=board->hud+1,.output_id=GPUD_SUNXIDE_OUTPUT,
        .format=GPUD_DISPLAY_FOURCC_ARGB8888,.src_w=GPUD_HUD_WIDTH,.src_h=GPUD_HUD_HEIGHT,
        .dst_x=(int32_t)mode->hdisplay-(int32_t)GPUD_HUD_WIDTH,.dst_w=GPUD_HUD_WIDTH,
        .dst_h=GPUD_HUD_HEIGHT,.alpha=65535};
    if (mode->hdisplay!=board->width || b->width!=GPUD_HUD_WIDTH || b->height!=GPUD_HUD_HEIGHT) {
        memset(out,0,sizeof(*out)); return -EINVAL;
    }
    return source_plane(&p,b,out);
}
static void gpud_sunxide_plan(const struct gpud_sunxide_scene *scene, const PIEGfxDE33Plane *hud, uint64_t token,
    uint64_t generation, uint64_t ownership, uint32_t revision, unsigned int hud_only, PIEGfxOVLPlan *plan)
{
    memset(plan,0,sizeof(*plan));
    plan->version=board->version; plan->size=board->plan_size;
    plan->token=token; plan->generation=generation; plan->ownership=ownership;
    plan->flags=hud_only?kPIEGfxDE33PlanHUDOnly:0; plan->hudRevision=revision;
    if (!hud_only) memcpy(plan->planes,scene->planes,board->hud*sizeof(*plan->planes));
    if (hud) plan->planes[board->hud]=*hud;
}
static int gpud_sunxide_planes(unsigned int first, struct gpud_display_plane *planes, unsigned int *count)
{
    *count=board->hud+1;
    if (first>*count) return -EINVAL;
    for (unsigned int i=first;i<*count;i++) {
        struct gpud_display_plane *p=&planes[i-first];
        int hud=i==board->hud;
        *p=(struct gpud_display_plane){
            .id=i+1, .zpos=i, .output_count=1, .possible_outputs={GPUD_SUNXIDE_OUTPUT},
            .type=hud?GPUD_DISPLAY_PLANE_HUD:i?GPUD_DISPLAY_PLANE_OVERLAY:GPUD_DISPLAY_PLANE_PRIMARY,
            .flags=hud?GPUD_DISPLAY_PLANE_RESERVED|GPUD_DISPLAY_PLANE_CAN_ALPHA:0,
            .max_width=hud?GPUD_HUD_WIDTH:board->width, .max_height=hud?GPUD_HUD_HEIGHT:board->height,
            .min_scale=65536, .max_scale=65536, .min_alpha=65535, .max_alpha=65535,
            .format_count=1, .formats={{.fourcc=hud?GPUD_DISPLAY_FOURCC_ARGB8888:GPUD_DISPLAY_FOURCC_XRGB8888}}
        };
        if (i && !hud) p->formats[p->format_count++].fourcc=GPUD_DISPLAY_FOURCC_ARGB8888;
        snprintf(p->name,sizeof(p->name),"%s",board->planes[i]);
    }
    return 0;
}
static void gpud_sunxide_output(const struct gpud_display_mode *mode, struct gpud_display_output *output)
{
    memset(output,0,sizeof(*output));
    output->id=output->connection=output->enabled=output->mode_count=1;
    snprintf(output->name,sizeof(output->name),"%s",board->output);
    output->modes[0]=output->current_mode=*mode;
}
static uint64_t gpud_sunxide_present_time(const PIEGfxDE33State *s, uint64_t frame_time_ns)
{
    uint64_t late=s->frame>s->appliedFrame?s->frame-s->appliedFrame:0;
    uint64_t back=late*s->frameNanoseconds;
    return frame_time_ns>back?frame_time_ns-back:0;
}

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
static PIEGfxOVLPlane hud_plane;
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
    size_t size=board->state_size;
    memset(state,0,sizeof(*state));
    kern_return_t result=IOConnectCallStructMethod(gpud_display_connection(),board->get_state,NULL,0,state,&size);
    if (result || size!=sizeof(*state) || !gpud_sunxide_state_valid(state,generation)) return -EIO;
    return 0;
}
static void merge_state(const PIEGfxDE33State *s)
{
    if (s->frame<kstate.frame || s->applied<kstate.applied || s->retired<kstate.retired) return;
    kstate=*s;
    if (s->flags&kPIEGfxDE33StateFault) { if (!fault) fprintf(stderr,"pie-gpud: %s kernel reports a display fault\n",board->name); fault=-EIO; }
    else if (selected && !(s->flags&kPIEGfxDE33StateOwned) && !fault) {
        fprintf(stderr,"pie-gpud: %s lost native ownership flags=%#x\n",board->name,s->flags); fault=-EIO;
    } else if (s->ownership!=ownership && !fault) {
        fprintf(stderr,"pie-gpud: %s ownership changed %llu to %llu\n",board->name,(unsigned long long)ownership,(unsigned long long)s->ownership);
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
    if (error) { if (!fault) fprintf(stderr,"pie-gpud: %s %s result=%d\n",board->name,board->state_text,error); fault=error; return; }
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
    uint64_t wait=2ULL*board->frame_ns;
    struct timespec relative={(time_t)(wait/1000000000ULL),(long)(wait%1000000000ULL)};
    pthread_cond_timedwait_relative_np(&work,&lock,&relative);
}
static int submit_locked(const PIEGfxOVLPlan *plan)
{
    PIEGfxDE33State state;
    for (unsigned int frames=0;;frames++) {
        size_t size=board->state_size;
        memset(&state,0,sizeof(state));
        pthread_mutex_unlock(&lock);
        kern_return_t result=IOConnectCallStructMethod(gpud_display_connection(),board->submit,plan,board->plan_size,&state,&size);
        int read=result?get_state(&state):0;
        pthread_mutex_lock(&lock);
        int error=map_result(result);
        if (!error && (size!=sizeof(state) || !gpud_sunxide_state_valid(&state,generation))) {
            fprintf(stderr,"pie-gpud: %s %s returned a malformed state bytes=%zu expected=%zu version=%u size=%u generation=%llu expected=%llu\n",
                board->name,board->submit_text,size,sizeof(state),state.version,state.size,
                (unsigned long long)state.generation,(unsigned long long)generation);
            return -EIO;
        }
        if (!error) merge_state(&state);
        else if (read) {
            if (!fault) fprintf(stderr,"pie-gpud: %s %s after a failed submit result=%d\n",board->name,board->state_text,read);
            fault=fault?fault:read;
        } else merge_state(&state);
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
        PIEGfxOVLPlan plan;
        gpud_sunxide_plan(&job.scene,&hud_plane,token,generation,ownership,revision,!full,&plan);
        if (full) { job.stage=JOB_SUBMITTING; job.token=token; }
        submitting=1;
        int error=submit_locked(&plan);
        submitting=0;
        if (!error) {
            last_token=token; hud_submitted=revision; accepted=1;
            if (full) job.stage=JOB_ARMED;
        } else {
            fprintf(stderr,"pie-gpud: %s %s token=%llu hud_only=%u result=%d armed=%llu applied=%llu retired=%llu flags=%#x\n",board->name,board->submit_text,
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
static int select_board(void)
{
    io_registry_entry_t root=IORegistryEntryFromPath(kIOMainPortDefault,"IODeviceTree:/");
    if (!root) return 0;
    CFTypeRef value=IORegistryEntryCreateCFProperty(root,CFSTR("compatible"),kCFAllocatorDefault,0);
    IOObjectRelease(root);
    int found=0;
    if (value && CFGetTypeID(value)==CFDataGetTypeID()) {
        const char *data=(const char *)CFDataGetBytePtr(value);
        size_t length=(size_t)CFDataGetLength(value);
        for (size_t i=0;i<length;) {
            size_t n=strnlen(data+i,length-i);
            for (unsigned int j=0;j<sizeof(boards)/sizeof(boards[0]);j++) {
                const char *wanted=boards[j].compatible;
                if (n==strlen(wanted) && !memcmp(data+i,wanted,n)) {
                    board=&boards[j];
                    found=1;
                    break;
                }
            }
            if (found) break;
            i+=n+1;
        }
    }
    if (value) CFRelease(value);
    return found;
}
int gpud_sunxide_admit(void)
{
    admitted=0;
    if (!select_board()) return 0;
    gpud_sunxide_display_ops.name=board->name;
    io_service_t service=IOServiceGetMatchingService(kIOMainPortDefault,IOServiceMatching(kPIEGfxControllerClass));
    if (!service) return -ENODEV;
    io_connect_t client=0;
    kern_return_t opened=IOServiceOpen(service,mach_task_self(),kPIEGfxMetadataClient,&client);
    IOObjectRelease(service);
    if (opened) { fprintf(stderr,"pie-gpud: %s metadata open result=%#x; using Copy\n",board->name,opened); return -ENODEV; }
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
        size=board->state_size;
        if (IOConnectCallStructMethod(client,board->get_state,NULL,0,&state,&size) || size!=sizeof(state) ||
            !gpud_sunxide_state_valid(&state,boot.generation) || (state.flags&kPIEGfxDE33StateFault)) error=-EIO;
        else if (!(state.flags&kPIEGfxDE33StateOwned)) break;
        else if (i>=SUNXIDE_OWNED_RETRIES) error=-EBUSY;
        else usleep(50000);
    }
    IOServiceClose(client);
    fprintf(stderr,"pie-gpud: %s admission result=%d extensions=%#x conditions=%#x target_flags=%#x boot_flags=%#x connector=%u state_flags=%#x%s\n",board->name,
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
    uint64_t wanted=board->extension,granted=0;
    uint32_t count=1;
    int error=0;
    if (IOConnectCallStructMethod(client,kPIEGfxGetInfoExtended,NULL,0,&info,&size) || size!=sizeof(info) ||
        gpud_sunxide_info(&info,&target)) error=-ENODEV;
    else if (IOConnectCallScalarMethod(client,kPIEGfxNegotiateExtensions,&wanted,1,&granted,&count) || count!=1 ||
        !(granted&board->extension)) error=-EPERM;
    fprintf(stderr,"pie-gpud: %s negotiate result=%d granted=%#llx\n",board->name,error,(unsigned long long)granted);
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
    if (!gpud_target_available(board->target) || !gpud_display_connection()) return -ENODEV;
    PIEGfxBootMode boot={0};
    struct gpud_display_mode checked;
    size_t size=sizeof(boot);
    if (IOConnectCallStructMethod(gpud_display_connection(),kPIEGfxGetBootMode,NULL,0,&boot,&size) || size!=sizeof(boot) ||
        gpud_sunxide_mode(&boot,&checked)) {
        fprintf(stderr,"pie-gpud: %s requires the checked %s boot mode\n",board->name,board->boot_text);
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
    if (error) { pthread_mutex_unlock(&lock); fprintf(stderr,"pie-gpud: %s state result=%d flags=%#x\n",board->name,error,state.flags); return error; }
    kstate=state; ownership=state.ownership; mode=checked;
    next_token=state.armed>state.applied?state.armed:state.applied;
    pthread_mutex_unlock(&lock);
    irq=gpud_irq_attach_index(boot.interruptIndex,interrupt,NULL);
    if (!irq) { fprintf(stderr,"pie-gpud: %s %s=%u unavailable\n",board->name,board->irq_text,boot.interruptIndex); return -EIO; }
    if (pthread_create(&worker,NULL,run,NULL)) { gpud_platform_irq_detach(irq); irq=NULL; return -EIO; }
    pthread_mutex_lock(&lock);
    started=selected=1; released=0;
    pthread_mutex_unlock(&lock);
    fprintf(stderr,"pie-gpud: %s %s %ux%u refresh_ns=%u %s interrupt=%u ownership=%llu\n",board->name,
        board->output,mode.hdisplay,mode.vdisplay,board->frame_ns,board->layout_text,boot.interruptIndex,(unsigned long long)ownership);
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
        fprintf(stderr,"pie-gpud: %s stop with token=%llu retired=%llu; ReleaseDisplay retires it\n",board->name,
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
    memset(out,0,board->hud*sizeof(*out));
    if (s->count>board->hud) return -EINVAL;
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
    struct gpud_sunxide_source source[kPIEGfxOVLPlaneHUD];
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
    PIEGfxOVLPlane hud={0};
    if (first) {
        unsigned int port=0,w=0,h=0;
        struct gpud_sunxide_source hud_source;
        error=gpud_hud_prepare(GPUD_SUNXIDE_OUTPUT,mode.hdisplay,mode.vdisplay,&port,&w,&h);
        if (!error) error=pin_hud(port,&hud_source);
        if (!error) error=gpud_sunxide_hud_plane(&hud_source,&mode,&hud);
        if (error) { fprintf(stderr,"pie-gpud: %s HUD plane result=%d\n",board->name,error); return error; }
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
    PIEGfxOVLPlane plane;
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
    *sequence=kstate.frame; *timestamp=abs_ns(kstate.frameTime); *refresh=board->frame_ns;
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
struct gpud_display_ops gpud_sunxide_display_ops = {
    .name="sunxide", .generation=sunxide_generation, .outputs=sunxide_outputs, .planes=gpud_sunxide_planes,
    .check=sunxide_check, .commit=sunxide_commit, .hud_swap=sunxide_hud, .poll=sunxide_poll, .close=sunxide_close,
    .vblank=sunxide_vblank, .vblank_arm=sunxide_vblank_arm, .acquire=sunxide_acquire, .retired=sunxide_retired_token,
    .stats=sunxide_stats
};
