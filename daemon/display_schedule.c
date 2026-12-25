/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "gpud_display_schedule.h"
#include "gpud_timeline.h"
#include "gpud_loop.h"
#include "gpud_hud.h"
#define IDLE_EVENTS (GPUD_DISPLAY_MAX_BUFFERS * 2U)
#define RETIRING_SCENES 4U
#define HUD_TIMER 3U
struct buffer {
    struct gpud_surface surface;
    struct gpud_display_buffer_layout layout;
    unsigned int id, port, client, queued, submitted, screen, retiring, busy, ycbcr;
    uint64_t used;
};
struct job {
    struct gpud_display_atomic atomic;
    struct gpud_display_plane_state states[GPUD_DISPLAY_MAX_PLANES];
    unsigned int ports[GPUD_DISPLAY_MAX_PLANES];
    struct gpud_surface surfaces[GPUD_DISPLAY_MAX_PLANES];
    struct buffer *buffers[GPUD_DISPLAY_MAX_PLANES];
    void *acquire, *release, *prepared;
    unsigned int stage, flags;
    uint64_t accepted,expected_sequence;
};
struct output {
    unsigned int id, enabled, count;
    struct gpud_display_mode mode;
    struct buffer *screen[GPUD_DISPLAY_MAX_PLANES];
    struct job pending;
    void *shown_release;
    uint64_t sequence, timestamp, presented, refresh, hud_target;
};
struct retiring { struct buffer *buffers[GPUD_DISPLAY_MAX_PLANES]; unsigned int count; uint64_t token; void *release; };
static struct buffer buffers[GPUD_DISPLAY_MAX_BUFFERS];
static struct output outputs[GPUD_DISPLAY_MAX_OUTPUTS];
static struct retiring retiring[RETIRING_SCENES];
static struct gpud_display_update idle_events[IDLE_EVENTS];
static unsigned int idle_first, idle_count, next_id;
static uint64_t bytes, age;
static struct gpud_display_stats stats;
static unsigned int revoked;
static unsigned long long hud_timer_at=~0ULL;
static pthread_mutex_t holds_lock=PTHREAD_MUTEX_INITIALIZER;
static unsigned int held[GPUD_DISPLAY_MAX_BUFFERS], held_count;
extern void gpud_display_port_release(unsigned int);
static unsigned int refs(const struct buffer *b) { return b->queued+b->submitted+b->screen+b->retiring; }
static void publish_holds(void)
{
    unsigned int next[GPUD_DISPLAY_MAX_BUFFERS],count=0,ended=0;
    for (unsigned int i=0;i<GPUD_DISPLAY_MAX_BUFFERS;i++)
        if (buffers[i].port && buffers[i].surface.identity && refs(&buffers[i])) next[count++]=buffers[i].surface.identity;
    pthread_mutex_lock(&holds_lock);
    for (unsigned int i=0;i<held_count && !ended;i++) {
        unsigned int kept=0;
        for (unsigned int j=0;j<count && !kept;j++) kept=next[j]==held[i];
        ended=!kept;
    }
    memcpy(held,next,count*sizeof(next[0])); held_count=count;
    pthread_mutex_unlock(&holds_lock);
    if (ended) gpud_release_display_retired();
}
int gpud_display_holds_surface(unsigned int identity)
{
    int found=0;
    pthread_mutex_lock(&holds_lock);
    for (unsigned int i=0;i<held_count && !found;i++) found=held[i]==identity;
    pthread_mutex_unlock(&holds_lock);
    return identity && found;
}
static struct buffer *find_buffer(unsigned int id)
{
    for (unsigned int i=0;i<GPUD_DISPLAY_MAX_BUFFERS;i++) if (buffers[i].port && buffers[i].id==id && buffers[i].client) return &buffers[i];
    return NULL;
}
static void drop(struct buffer *b)
{
    gpud_display_evict(b->surface.identity);
    if (b->surface.handle) gpud_surface_release(b->surface.handle);
    gpud_display_port_release(b->port); bytes-=b->surface.length;
    memset(b,0,sizeof(*b));
}
static struct buffer *evict(void)
{
    struct buffer *oldest=NULL;
    for (unsigned int i=0;i<GPUD_DISPLAY_MAX_BUFFERS;i++) {
        struct buffer *b=&buffers[i];
        if (!b->port) return b;
        if (!b->client && !refs(b) && (!oldest || b->used<oldest->used)) oldest=b;
    }
    if (oldest) drop(oldest);
    return oldest;
}
static void retired(void)
{
    for (unsigned int i=0;i<GPUD_DISPLAY_MAX_BUFFERS;i++) {
        struct buffer *b=&buffers[i];
        if (!b->port || !b->busy || refs(b)) continue;
        b->busy=0; b->used=++age;
        if (idle_count<IDLE_EVENTS) {
            idle_events[(idle_first+idle_count++)%IDLE_EVENTS]=(struct gpud_display_update){
                .kind=GPUD_DISPLAY_BUFFER_IDLE,.cookie=b->id,.timestamp_ns=gpud_loop_now()};
        }
    }
    for (unsigned int i=0;i<GPUD_DISPLAY_MAX_BUFFERS;i++) {
        struct buffer *b=&buffers[i];
        if (b->port && !b->client && !refs(b)) drop(b);
    }
    publish_holds();
}
static void retire_tokens(void)
{
    unsigned int cleared=0;
    for (unsigned int i=0;i<RETIRING_SCENES;i++) {
        struct retiring *r=&retiring[i];
        if (!r->token || gpud_display_retired(r->token)<=0) continue;
        for (unsigned int j=0;j<r->count;j++) r->buffers[j]->retiring--;
        gpud_timelines_finish(r->release);
        memset(r,0,sizeof(*r)); cleared=1;
    }
    if (cleared) retired();
}
static unsigned int retiring_free(void)
{
    unsigned int free_slots=0,pending=0;
    for (unsigned int i=0;i<RETIRING_SCENES;i++) free_slots+=!retiring[i].token;
    for (unsigned int i=0;i<GPUD_DISPLAY_MAX_OUTPUTS;i++) pending+=outputs[i].pending.stage!=0;
    return free_slots>pending;
}
static int same_layout(const struct gpud_display_buffer_layout *l,const struct gpud_surface_layout *s)
{
    if (l->plane_count!=s->plane_count || l->modifier!=s->modifier) return 0;
    for (unsigned int i=0;i<4;i++) if (l->offsets[i]!=s->offsets[i] || l->pitches[i]!=s->pitches[i]) return 0;
    return 1;
}
static int format_offered(unsigned int plane,uint32_t fourcc,uint64_t modifier)
{
    struct gpud_display_plane planes[GPUD_DISPLAY_MAX_PLANES];
    unsigned int total=0,first=0;
    do {
        int error=gpud_display_planes(first,planes,&total);
        if (error) return error;
        for (unsigned int i=0;i<GPUD_DISPLAY_MAX_PLANES && first+i<total;i++) {
            const struct gpud_display_plane *p=&planes[i];
            if (plane?p->id!=plane:!!(p->flags&GPUD_DISPLAY_PLANE_RESERVED)) continue;
            for (unsigned int f=0;f<p->format_count && f<GPUD_DISPLAY_MAX_FORMATS;f++)
                if (p->formats[f].fourcc==fourcc && p->formats[f].modifier==modifier) return 0;
        }
        first+=GPUD_DISPLAY_MAX_PLANES;
    } while (first<total);
    return -EINVAL;
}
static int rejected_surface(const struct gpud_display_buffer_layout *l)
{
    static unsigned int reports;
    if (reports<8) {
        reports++;
        fprintf(stderr,"pie-gpud: rejected surface width=%u height=%u format=%#x planes=%u modifier=%#llx\n",
            l->width,l->height,l->fourcc,l->plane_count,(unsigned long long)l->modifier);
    }
    return -EINVAL;
}
int gpud_display_import(unsigned int port,const struct gpud_display_buffer_layout *l,unsigned int *id,unsigned long long *length)
{
    int error=format_offered(0,l->fourcc,l->modifier);
    if (error) return error==-EINVAL?rejected_surface(l):error;
    if ((l->plane_count!=1 || l->modifier) && !(gpud_display_capabilities()&GPUD_DISPLAY_CAP_LAYOUTS)) return rejected_surface(l);
    struct gpud_surface info; struct gpud_surface_layout found;
    error=gpud_surface_describe(port,&info,&found);
    if (error) return error;
    if (info.width!=l->width || info.height!=l->height || info.format!=l->fourcc || !same_layout(l,&found) ||
        info.length>GPUD_DISPLAY_BUFFER_BYTES) return rejected_surface(l);
    while (bytes>GPUD_DISPLAY_BUFFER_BYTES-info.length) {
        struct buffer *oldest=NULL;
        for (unsigned int i=0;i<GPUD_DISPLAY_MAX_BUFFERS;i++) {
            struct buffer *b=&buffers[i];
            if (b->port && !b->client && !refs(b) && (!oldest || b->used<oldest->used)) oldest=b;
        }
        if (!oldest) return -ENOSPC;
        drop(oldest);
    }
    struct buffer *b=evict(); if (!b) return -ENOSPC;
    if (!(gpud_display_capabilities()&GPUD_DISPLAY_CAP_COPY)) { error=gpud_surface_pin(port,&info); if (error) return error; }
    error=gpud_display_port_retain(port);
    if (error) { if (info.handle) gpud_surface_release(info.handle); return error; }
    unsigned int value=++next_id; if (!value) value=++next_id;
    *b=(struct buffer){.surface=info,.layout=*l,.id=value,.port=port,.client=1,.used=++age,
        .ycbcr=(unsigned int)gpud_surface_ycbcr(l->fourcc)};
    bytes+=info.length; *id=value; *length=info.length; return 0;
}
void gpud_display_schedule_epoch(unsigned long long epoch) { next_id=(unsigned int)(epoch/1000U); }
int gpud_display_surface(unsigned int port,struct gpud_surface *out)
{
    for (unsigned int i=0;i<GPUD_DISPLAY_MAX_BUFFERS;i++) if (buffers[i].port==port) { *out=buffers[i].surface; return 0; }
    return -ENOENT;
}
int gpud_display_surface_layout(unsigned int port,struct gpud_surface_layout *out)
{
    for (unsigned int i=0;i<GPUD_DISPLAY_MAX_BUFFERS;i++) if (port && buffers[i].port==port) {
        const struct gpud_display_buffer_layout *l=&buffers[i].layout;
        *out=(struct gpud_surface_layout){.modifier=l->modifier,.plane_count=l->plane_count};
        memcpy(out->offsets,l->offsets,sizeof(out->offsets)); memcpy(out->pitches,l->pitches,sizeof(out->pitches));
        return 0;
    }
    return -ENOENT;
}
int gpud_display_buffer_release(unsigned int id)
{
    struct buffer *b=find_buffer(id); if (!b) return -ENOENT;
    b->client=0; b->used=++age;
    if (!refs(b)) drop(b);
    return 0;
}
static struct output *find_output(unsigned int id)
{
    struct output *empty=NULL;
    for (unsigned int i=0;i<GPUD_DISPLAY_MAX_OUTPUTS;i++) {
        if (outputs[i].id==id) return &outputs[i];
        if (!outputs[i].id && !empty) empty=&outputs[i];
    }
    return empty;
}
static void end_points(struct job *j,int error)
{
    gpud_timelines_discard(j->acquire,j->release,error);
    j->acquire=j->release=NULL;
}
static int submit(struct output *o)
{
    struct job *j=&o->pending;
    if (revoked || j->stage!=1) return 0;
    int ready=gpud_timelines_ready(j->acquire);
    if (ready<=0) return ready;
    if (j->atomic.target_sequence && o->sequence+1<j->atomic.target_sequence)
        return gpud_display_vblank_arm(o->id,j->atomic.target_sequence-1,1);
    gpud_display_vblank_arm(o->id,0,1);
    j->expected_sequence=j->atomic.target_sequence;
    if (!j->expected_sequence && !(gpud_display_capabilities()&GPUD_DISPLAY_CAP_COPY)) {
        unsigned long long seq=0,stamp=0,refresh=0;
        if (!gpud_display_vblank(o->id,&seq,&stamp,&refresh)) j->expected_sequence=seq+1;
    }
    struct gpud_display_state state={.output_id=o->id,.enabled=j->atomic.enabled,.count=j->atomic.plane_count,
        .flags=j->flags,.cookie=j->atomic.cookie,.mode=j->atomic.mode,.planes=j->states,.ports=j->ports,.surfaces=j->surfaces};
    int error=gpud_display_submit_state(&state,j->prepared);
    gpud_display_discard_state(j->prepared); j->prepared=NULL;
    if (error==-EAGAIN) {
        error=gpud_display_validate_state(&state,&j->prepared);
        if (!error) error=gpud_display_submit_state(&state,j->prepared);
        else error=-ESTALE;
        gpud_display_discard_state(j->prepared); j->prepared=NULL;
        if (error==-EAGAIN) error=-ESTALE;
    }
    if (error) return error;
    gpud_timelines_finish(j->acquire); j->acquire=NULL;
    for (unsigned int i=0;i<j->atomic.plane_count;i++) { j->buffers[i]->queued--; j->buffers[i]->submitted++; }
    j->stage=2; return 0;
}
int gpud_display_atomic(const struct gpud_display_request *r)
{
    if (revoked) return -ENODEV;
    const struct gpud_display_atomic *a=&r->data.atomic;
    struct output *o=find_output(a->output_id); if (!o) return -ENOSPC;
    if (o->pending.stage && !(r->flags&GPUD_DISPLAY_TEST_ONLY)) return -EBUSY;
    if (!(r->flags&GPUD_DISPLAY_TEST_ONLY)) { retire_tokens(); if (!retiring_free()) return -EBUSY; }
    if (a->target_sequence && !o->enabled) return -EINVAL;
    if (!(r->flags&GPUD_DISPLAY_ALLOW_MODESET) && (!o->enabled || memcmp(&o->mode,&a->mode,sizeof(a->mode)))) return -EINVAL;
    if ((gpud_display_capabilities()&GPUD_DISPLAY_CAP_COPY) && a->target_sequence) return -ENOTSUP;
    struct job job={.atomic=*a,.flags=r->flags,.accepted=gpud_loop_now()};
    for (unsigned int i=0;i<a->plane_count;i++) {
        const struct gpud_display_atomic_plane *p=&a->planes[i]; struct buffer *b=find_buffer(p->buffer);
        if (!b) return -ENOENT;
        if (p->src_x>b->surface.width || p->src_w>b->surface.width-p->src_x || p->src_y>b->surface.height ||
            p->src_h>b->surface.height-p->src_y) return -EINVAL;
        int offered=format_offered(p->plane_id,b->layout.fourcc,b->layout.modifier);
        if (offered) return offered;
        if ((p->flags&(GPUD_DISPLAY_STATE_MATRIX_MASK|GPUD_DISPLAY_STATE_RANGE_FULL)) &&
            (!b->ycbcr || !(gpud_display_capabilities()&GPUD_DISPLAY_CAP_LAYOUTS))) return -EINVAL;
        job.buffers[i]=b; job.ports[i]=b->port; job.surfaces[i]=b->surface;
        job.states[i]=(struct gpud_display_plane_state){.plane_id=p->plane_id,.output_id=a->output_id,
            .format=b->surface.format,
            .src_x=p->src_x,.src_y=p->src_y,.src_w=p->src_w,.src_h=p->src_h,.dst_x=p->dst_x,.dst_y=p->dst_y,
            .dst_w=p->dst_w,.dst_h=p->dst_h,.alpha=p->alpha,.flags=p->flags};
    }
    struct gpud_display_state state={.output_id=a->output_id,.enabled=a->enabled,.count=a->plane_count,
        .flags=r->flags,.cookie=a->cookie,.mode=a->mode,.planes=job.states,.ports=job.ports,.surfaces=job.surfaces};
    struct gpud_timeline_point checked_inputs[GPUD_DISPLAY_MAX_PLANES],checked_output;
    unsigned int checked_count=0;
    for (unsigned int i=0;i<a->plane_count;i++) if (a->planes[i].acquire_value)
        checked_inputs[checked_count++]=(struct gpud_timeline_point){r->ports[GPUD_DISPLAY_ACQUIRE_PORT+i].name,a->planes[i].acquire_value};
    checked_output=(struct gpud_timeline_point){r->ports[GPUD_DISPLAY_RELEASE_PORT].name,a->release_value};
    int error=gpud_timelines_check(checked_inputs,checked_count,a->release_value?&checked_output:NULL,!!a->release_value);
    if (!error) error=gpud_display_validate_state(&state,&job.prepared);
    if (error || (r->flags&GPUD_DISPLAY_TEST_ONLY)) { gpud_display_discard_state(job.prepared); return error; }
    struct gpud_timeline_point points[GPUD_DISPLAY_MAX_PLANES]; unsigned int n=0;
    for (unsigned int i=0;i<a->plane_count;i++) if (a->planes[i].acquire_value)
        points[n++]=(struct gpud_timeline_point){r->ports[GPUD_DISPLAY_ACQUIRE_PORT+i].name,a->planes[i].acquire_value};
    error=gpud_timelines_create(points,n,NULL,0,&job.acquire);
    if (error) { gpud_display_discard_state(job.prepared); return error; }
    if (a->release_value) {
        struct gpud_timeline_point point={r->ports[GPUD_DISPLAY_RELEASE_PORT].name,a->release_value};
        error=gpud_timelines_create(NULL,0,&point,1,&job.release);
        if (error) { gpud_timelines_finish(job.acquire); gpud_display_discard_state(job.prepared); return error; }
    }
    for (unsigned int i=0;i<a->plane_count;i++) job.buffers[i]->queued++;
    job.stage=1; o->id=a->output_id; o->pending=job;
    publish_holds();
    error=submit(o);
    if (error) {
        for (unsigned int i=0;i<a->plane_count;i++) job.buffers[i]->queued--;
        gpud_display_discard_state(o->pending.prepared);
        end_points(&o->pending,error);
        memset(&o->pending,0,sizeof(o->pending)); retired(); return error;
    }
    for (unsigned int i=0;i<a->plane_count;i++) job.buffers[i]->busy=1;
    return 0;
}
static void finish(struct output *o,struct gpud_display_update *u)
{
    struct job *j=&o->pending;
    if (!j->stage) return;
    u->cookie=j->atomic.cookie;
    if (!u->refresh_ns) u->refresh_ns=j->atomic.mode.clock?(uint64_t)j->atomic.mode.htotal*j->atomic.mode.vtotal*1000000ULL/j->atomic.mode.clock:0;
    if (gpud_display_capabilities()&GPUD_DISPLAY_CAP_COPY) { u->flags|=GPUD_DISPLAY_PRESENT_COPY; u->refresh_ns=0; }
    if (j->atomic.target_sequence && u->sequence>j->atomic.target_sequence) u->flags|=GPUD_DISPLAY_PRESENT_TARGET_MISSED;
    if (!u->result) {
        if (!o->enabled || (j->flags&GPUD_DISPLAY_ALLOW_MODESET)) gpud_display_owned();
        struct retiring *scene=NULL;
        void *replaced=o->shown_release;
        for (unsigned int i=0;u->token && o->count && !scene && i<RETIRING_SCENES;i++) if (!retiring[i].token) scene=&retiring[i];
        if (u->token && o->count && !scene)
            fprintf(stderr,"pie-gpud: display retiring scenes full output=%u token=%llu; replaced buffers retired at present\n",
                o->id,(unsigned long long)u->token);
        for (unsigned int i=0;i<o->count;i++) {
            o->screen[i]->screen--;
            if (scene) { o->screen[i]->retiring++; scene->buffers[scene->count++]=o->screen[i]; }
        }
        if (scene) { scene->token=u->token; scene->release=replaced; replaced=NULL; }
        gpud_timelines_finish(replaced);
        o->count=j->atomic.plane_count; o->enabled=j->atomic.enabled; o->mode=j->atomic.mode;
        if (!o->enabled) gpud_hud_off(o->id);
        for (unsigned int i=0;i<o->count;i++) { j->buffers[i]->submitted--; j->buffers[i]->screen++; o->screen[i]=j->buffers[i]; }
        o->shown_release=j->release; j->release=NULL;
        if (gpud_display_capabilities()&GPUD_DISPLAY_CAP_COPY) {
            for (unsigned int i=0;i<o->count;i++) o->screen[i]->screen--;
            o->count=0;
        }
        if (!(gpud_display_capabilities()&GPUD_DISPLAY_CAP_COPY) && j->expected_sequence && u->sequence>j->expected_sequence)
            __atomic_add_fetch(&stats.missed_sequences,u->sequence-j->expected_sequence,__ATOMIC_RELAXED);
        o->presented=u->sequence;
        gpud_hud_completed(u->output_id,u->timestamp_ns,u->direct);
        __atomic_add_fetch(&stats.presented,1,__ATOMIC_RELAXED);
        if (j->accepted && u->timestamp_ns && u->timestamp_ns>=j->accepted) {
            uint64_t latency=u->timestamp_ns-j->accepted;
            __atomic_add_fetch(&stats.latch_latency_ns,latency,__ATOMIC_RELAXED);
            if (latency>stats.max_latch_latency_ns) __atomic_store_n(&stats.max_latch_latency_ns,latency,__ATOMIC_RELAXED);
        }
    } else {
        for (unsigned int i=0;i<j->atomic.plane_count;i++) {
            if (j->stage==1) j->buffers[i]->queued--; else j->buffers[i]->submitted--;
        }
        end_points(j,u->result);
        gpud_display_discard_state(j->prepared);
        __atomic_add_fetch(&stats.discarded,1,__ATOMIC_RELAXED);
        u->kind=GPUD_DISPLAY_DISCARDED;
    }
    memset(j,0,sizeof(*j)); retired();
}
static void hud_arm(void);
static void hud_timer(void *context,unsigned long long now)
{
    (void)context; (void)now;
    hud_timer_at=~0ULL;
    if (revoked) return;
    gpud_hud_tick(); hud_arm();
}
static void hud_timer_stop(void)
{
    if (hud_timer_at!=~0ULL) gpud_loop_timer_cancel(GPUD_LOOP_DISPLAY,HUD_TIMER);
    hud_timer_at=~0ULL;
}
static void hud_arm(void)
{
    unsigned int copy=!!(gpud_display_capabilities()&GPUD_DISPLAY_CAP_COPY);
    for (unsigned int i=0;i<GPUD_DISPLAY_MAX_OUTPUTS;i++) if (outputs[i].id) {
        unsigned int wait=gpud_hud_vblank_wait(outputs[i].id);
        if (wait && !outputs[i].hud_target && !copy) {
            unsigned long long seq=0,stamp=0,refresh=0;
            if (!gpud_display_vblank(outputs[i].id,&seq,&stamp,&refresh) && seq>outputs[i].sequence) {
                outputs[i].sequence=seq; outputs[i].timestamp=stamp;
            }
        }
        uint64_t target=wait?outputs[i].sequence+wait:0;
        if (target!=outputs[i].hud_target && !gpud_display_vblank_arm(outputs[i].id,target,2)) outputs[i].hud_target=target;
    }
    unsigned long long due=copy?~0ULL:gpud_hud_next_tick(gpud_loop_now());
    if (due==~0ULL) hud_timer_stop();
    else if (due<hud_timer_at && !gpud_loop_timer_set(GPUD_LOOP_DISPLAY,HUD_TIMER,due,hud_timer,NULL)) hud_timer_at=due;
}
int gpud_display_schedule_busy(void)
{
    if (idle_count) return 1;
    for (unsigned int i=0;i<RETIRING_SCENES;i++) if (retiring[i].token) return 1;
    for (unsigned int i=0;i<GPUD_DISPLAY_MAX_OUTPUTS;i++)
        if (outputs[i].id && (outputs[i].pending.stage || outputs[i].hud_target)) return 1;
    return 0;
}
int gpud_display_schedule_poll(struct gpud_display_update *u)
{
    if (revoked) {
        struct gpud_display_update ignored;
        int result=gpud_display_poll(&ignored);
        return result<0?result:0;
    }
    gpud_hud_tick(); hud_arm();
    for (unsigned int i=0;i<GPUD_DISPLAY_MAX_OUTPUTS;i++) if (outputs[i].pending.stage==1) {
        int error=submit(&outputs[i]);
        if (error) { *u=(struct gpud_display_update){.kind=GPUD_DISPLAY_DISCARDED,.output_id=outputs[i].id,
            .timestamp_ns=gpud_loop_now(),.result=error}; finish(&outputs[i],u); return 1; }
    }
    retire_tokens();
    if (idle_count) { *u=idle_events[idle_first++%IDLE_EVENTS]; idle_count--; return 1; }
    int result=gpud_display_poll(u);
    if (!result) {
        retire_tokens();
        if (idle_count) { *u=idle_events[idle_first++%IDLE_EVENTS]; idle_count--; return 1; }
    }
    if (result<=0) return result;
    if (u->kind==GPUD_DISPLAY_PRESENTED || u->kind==GPUD_DISPLAY_VBLANK) {
        struct output *o=find_output(u->output_id);
        if (o) { o->sequence=u->sequence; o->timestamp=u->timestamp_ns;
            if (u->kind==GPUD_DISPLAY_PRESENTED) finish(o,u);
            gpud_hud_event(u->output_id,u->sequence,u->timestamp_ns,u->hud_latched); }
    }
    return result;
}
void gpud_display_schedule_revoke(void)
{
    revoked=1; hud_timer_stop();
    for (unsigned int i=0;i<GPUD_DISPLAY_MAX_OUTPUTS;i++)
        if (outputs[i].id) {
            gpud_display_vblank_arm(outputs[i].id,0,1);
            gpud_display_vblank_arm(outputs[i].id,0,2); outputs[i].hud_target=0;
        }
}
int gpud_display_cancel_waiting(struct gpud_display_update *u)
{
    for (unsigned int i=0;i<GPUD_DISPLAY_MAX_OUTPUTS;i++) if (outputs[i].pending.stage==1) {
        *u=(struct gpud_display_update){.kind=GPUD_DISPLAY_DISCARDED,.output_id=outputs[i].id,
            .result=-ECANCELED,.timestamp_ns=gpud_loop_now()};
        finish(&outputs[i],u);
        return 1;
    }
    return 0;
}
int gpud_display_cancel_pending(struct gpud_display_update *u,unsigned int retired_scanout)
{
    for (unsigned int i=0;i<GPUD_DISPLAY_MAX_OUTPUTS;i++) if (outputs[i].pending.stage==1 || outputs[i].pending.stage==2) {
        *u=(struct gpud_display_update){.kind=GPUD_DISPLAY_DISCARDED,.output_id=outputs[i].id,
            .result=-ECANCELED,.timestamp_ns=gpud_loop_now()};
        if (retired_scanout || outputs[i].pending.stage==1) finish(&outputs[i],u);
        else {
            u->cookie=outputs[i].pending.atomic.cookie;
            outputs[i].pending.stage=3;
            __atomic_add_fetch(&stats.discarded,1,__ATOMIC_RELAXED);
        }
        return 1;
    }
    return 0;
}
void gpud_display_schedule_close(void)
{
    for (;;) {
        struct retiring *oldest=NULL;
        for (unsigned int i=0;i<RETIRING_SCENES;i++)
            if (retiring[i].token && (!oldest || retiring[i].token<oldest->token)) oldest=&retiring[i];
        if (!oldest) break;
        for (unsigned int n=0;n<oldest->count;n++) oldest->buffers[n]->retiring--;
        gpud_timelines_finish(oldest->release);
        memset(oldest,0,sizeof(*oldest));
    }
    for (unsigned int i=0;i<GPUD_DISPLAY_MAX_OUTPUTS;i++) {
        struct output *o=&outputs[i]; struct job *j=&o->pending;
        for (unsigned int n=0;n<o->count;n++) o->screen[n]->screen--;
        gpud_timelines_finish(o->shown_release);
        if (j->stage) {
            for (unsigned int n=0;n<j->atomic.plane_count;n++) {
                if (j->stage==1) j->buffers[n]->queued--; else j->buffers[n]->submitted--;
            }
            end_points(j,-ECANCELED); gpud_display_discard_state(j->prepared);
        }
    }
    retired();
    for (unsigned int i=0;i<GPUD_DISPLAY_MAX_BUFFERS;i++) if (buffers[i].port) drop(&buffers[i]);
    hud_timer_stop();
    memset(outputs,0,sizeof(outputs)); idle_first=idle_count=revoked=0;
}
void gpud_display_statistics(struct gpud_display_stats *out)
{
    out->presented=__atomic_load_n(&stats.presented,__ATOMIC_RELAXED);
    out->missed_sequences=__atomic_load_n(&stats.missed_sequences,__ATOMIC_RELAXED);
    out->latch_latency_ns=__atomic_load_n(&stats.latch_latency_ns,__ATOMIC_RELAXED);
    out->max_latch_latency_ns=__atomic_load_n(&stats.max_latch_latency_ns,__ATOMIC_RELAXED);
    out->hud_swaps=__atomic_load_n(&stats.hud_swaps,__ATOMIC_RELAXED);
    out->hud_deferrals=__atomic_load_n(&stats.hud_deferrals,__ATOMIC_RELAXED);
    out->hud_failures=__atomic_load_n(&stats.hud_failures,__ATOMIC_RELAXED);
    out->discarded=__atomic_load_n(&stats.discarded,__ATOMIC_RELAXED);
    out->buffer_bytes=bytes;
    out->underflows=out->missed_windows=out->spurious_interrupts=out->retiring=0;
    gpud_display_backend_stats(out);
}
void gpud_display_hud_stat(int error)
{ if (error==GPUD_HUD_DEFERRED) __atomic_add_fetch(&stats.hud_deferrals,1,__ATOMIC_RELAXED); else if (error) __atomic_add_fetch(&stats.hud_failures,1,__ATOMIC_RELAXED); else __atomic_add_fetch(&stats.hud_swaps,1,__ATOMIC_RELAXED); }
