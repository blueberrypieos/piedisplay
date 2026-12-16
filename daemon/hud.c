/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gpud_display_backend.h"
#include "gpud_display_schedule.h"
#include "gpud_hud.h"
#include "gpud_loop.h"
#include "gpud_scanout.h"
struct hud_pair {
    unsigned int refs;
    IOSurfaceRef surfaces[2]; mach_port_t ports[2];
};
struct hud_output {
    unsigned int id, width, height, front, prepared, awaiting, visible, next_visible, active, retiring, changing, swap_failed;
    struct gpud_hud_meter meter;
    IOSurfaceRef surfaces[2]; mach_port_t ports[2];
    struct hud_pair *pair;
    uint64_t swapped, sequence;
    char text[32];
};
static struct hud_output outputs[GPUD_DISPLAY_MAX_OUTPUTS];
static unsigned int enabled;
static struct hud_output *find(unsigned int id)
{
    for (unsigned int i=0;i<GPUD_DISPLAY_MAX_OUTPUTS;i++) if (outputs[i].id==id) return &outputs[i];
    return NULL;
}
struct gpud_hud_stage {
    struct hud_output candidate;
    unsigned int reused;
};
static void pair_release(struct hud_pair *pair)
{
    if (!pair || --pair->refs) return;
    for (unsigned int i=0;i<2;i++) {
        if (pair->ports[i]) mach_port_deallocate(mach_task_self(),pair->ports[i]);
        if (pair->surfaces[i]) CFRelease(pair->surfaces[i]);
    }
    free(pair);
}
static void dispose(struct hud_output *o)
{
    pair_release(o->pair);
    o->pair=NULL;
    memset(o->surfaces,0,sizeof(o->surfaces)); memset(o->ports,0,sizeof(o->ports));
}
static int blank(IOSurfaceRef surface)
{
    if (IOSurfaceLock(surface,0,NULL)) return -EIO;
    void *pixels=IOSurfaceGetBaseAddress(surface);
    if (pixels) memset(pixels,0,IOSurfaceGetAllocSize(surface));
    return IOSurfaceUnlock(surface,0,NULL) || !pixels?-EIO:0;
}
static int wipe(struct hud_output *o)
{
    for (unsigned int i=0;i<2;i++) if (blank(o->surfaces[i])) return -EIO;
    o->visible=o->next_visible=0; o->text[0]=0;
    return 0;
}
static int unused(const struct hud_output *o)
{
    return !o->active && !o->retiring && !o->awaiting && !o->prepared && (!o->pair || o->pair->refs==1);
}
static struct hud_output *claim(unsigned int id,unsigned int take)
{
    struct hud_output *slot=find(id);
    for (unsigned int i=0;i<GPUD_DISPLAY_MAX_OUTPUTS && !slot;i++) if (!outputs[i].id) slot=&outputs[i];
    for (unsigned int i=0;i<GPUD_DISPLAY_MAX_OUTPUTS && !slot;i++) if (unused(&outputs[i])) slot=&outputs[i];
    if (slot && take && slot->id!=id) { dispose(slot); memset(slot,0,sizeof(*slot)); }
    return slot;
}
void gpud_hud_stage_finish(struct gpud_hud_stage *stage,unsigned int how)
{
    if (!stage) return;
    struct hud_output *o=&stage->candidate;
    struct hud_output *slot=how==GPUD_HUD_STAGE_DROP?NULL:find(o->id);
    if (how==GPUD_HUD_STAGE_SPARE && slot && (slot->active || slot->retiring)) slot=NULL;
    else if (how!=GPUD_HUD_STAGE_DROP && !slot) slot=claim(o->id,1);
    if (!slot) {
        static int reported;
        if (how==GPUD_HUD_STAGE_ACCEPT && !reported) {
            fprintf(stderr,"pie-gpud: HUD output=%u has no free slot; that output shows no HUD\n",o->id);
            reported=1;
        }
        pair_release(o->pair);
    } else if (slot->id==o->id && slot->pair==o->pair) {
        pair_release(o->pair);
        if (how==GPUD_HUD_STAGE_ACCEPT) slot->active=1;
    } else {
        dispose(slot);
        *slot=*o;
        slot->active=how==GPUD_HUD_STAGE_ACCEPT;
    }
    free(stage);
}
int gpud_hud_stage_create(unsigned int id,unsigned int width,unsigned int height,struct gpud_hud_stage **result)
{
    *result=NULL;
    struct hud_output *slot=claim(id,0);
    if (!slot) return -ENOSPC;
    struct gpud_hud_stage *stage=calloc(1,sizeof(*stage));
    if (!stage) return -ENOMEM;
    struct hud_output *o=&stage->candidate;
    o->id=id; o->active=1;
    o->width=width<GPUD_HUD_WIDTH?width:GPUD_HUD_WIDTH;
    o->height=height<GPUD_HUD_HEIGHT?height:GPUD_HUD_HEIGHT;
    if (slot->id==id && slot->pair && slot->width==o->width && slot->height==o->height && (slot->active || (!slot->retiring && !wipe(slot)))) {
        *o=*slot; o->active=1; o->pair->refs++; stage->reused=1; *result=stage; return 0;
    }
    int error=-ENOMEM;
    o->pair=calloc(1,sizeof(*o->pair));
    if (!o->pair) goto fail;
    o->pair->refs=1;
    for (unsigned int i=0;i<2;i++) {
        o->surfaces[i]=o->pair->surfaces[i]=gpud_scanout_create(o->width,o->height,0x41523234U);
        if (!o->surfaces[i]) goto fail;
        o->ports[i]=o->pair->ports[i]=IOSurfaceCreateMachPort(o->surfaces[i]);
        if (!MACH_PORT_VALID(o->ports[i])) { o->ports[i]=o->pair->ports[i]=0; goto fail; }
        error=blank(o->surfaces[i]);
        if (error) goto fail;
        error=-ENOMEM;
    }
    *result=stage; return 0;
fail:
    dispose(o); free(stage); return error;
}
int gpud_hud_stage_buffer(struct gpud_hud_stage *stage,unsigned int index,unsigned int *port,unsigned int *w,unsigned int *h)
{
    if (!stage || index>1) return -EINVAL;
    struct hud_output *o=&stage->candidate;
    *port=o->ports[index]; *w=o->width; *h=o->height; return 0;
}
unsigned int gpud_hud_stage_front(struct gpud_hud_stage *stage) { return stage->candidate.front; }
int gpud_hud_prepare(unsigned int id,unsigned int width,unsigned int height,unsigned int *port,unsigned int *w,unsigned int *h)
{
    struct gpud_hud_stage *stage;
    int error=gpud_hud_stage_create(id,width,height,&stage);
    if (error) return error;
    error=gpud_hud_stage_buffer(stage,gpud_hud_stage_front(stage),port,w,h);
    gpud_hud_stage_finish(stage,error?GPUD_HUD_STAGE_DROP:GPUD_HUD_STAGE_ACCEPT); return error;
}
int gpud_hud_buffer(unsigned int id,unsigned int index,unsigned int *port,unsigned int *w,unsigned int *h)
{
    struct hud_output *o=find(id);
    if (!o || index>1 || !o->ports[index]) return -ENOENT;
    *port=o->ports[index]; *w=o->width; *h=o->height; return 0;
}
void gpud_hud_completed(unsigned int id,uint64_t timestamp,unsigned int direct)
{
    (void)timestamp;
    struct hud_output *o=find(id); if (!o) return;
    if (o->changing) o->retiring=0;
    o->changing=0; gpud_hud_record(&o->meter,gpud_loop_now(),direct);
}
void gpud_hud_submitted(unsigned int id,unsigned int changes)
{
    struct hud_output *o=find(id); if (o) o->changing=changes;
}
int gpud_hud_control(unsigned int flags,unsigned int *setting,unsigned int *visible)
{
    if (flags>GPUD_DISPLAY_HUD_QUERY) return -EINVAL;
    if (flags!=GPUD_DISPLAY_HUD_QUERY && enabled!=(flags==GPUD_DISPLAY_HUD_ON)) {
        enabled=flags==GPUD_DISPLAY_HUD_ON;
        for (unsigned int i=0;i<GPUD_DISPLAY_MAX_OUTPUTS;i++) if (!outputs[i].awaiting) outputs[i].prepared=0;
    }
    *setting=enabled; *visible=0;
    for (unsigned int i=0;i<GPUD_DISPLAY_MAX_OUTPUTS;i++) *visible+=outputs[i].visible;
    return 0;
}
unsigned int gpud_hud_vblank_wait(unsigned int id)
{
    struct hud_output *o=find(id);
    if (!o || !o->active || !gpud_display_service_owns()) return 0;
    return o->awaiting || o->prepared;
}
int gpud_hud_shown(unsigned int id)
{
    struct hud_output *o=find(id);
    return o && o->active && (enabled || o->visible || o->awaiting || o->prepared);
}
int gpud_hud_pending(void)
{
    for (unsigned int i=0;i<GPUD_DISPLAY_MAX_OUTPUTS;i++) {
        const struct hud_output *o=&outputs[i];
        if (o->id && o->active && (o->awaiting || o->prepared)) return 1;
    }
    return 0;
}
unsigned long long gpud_hud_next_tick(unsigned long long now)
{
    unsigned long long due=~0ULL;
    if (!gpud_display_service_owns()) return due;
    for (unsigned int i=0;i<GPUD_DISPLAY_MAX_OUTPUTS;i++) {
        struct hud_output *o=&outputs[i];
        if (!o->id || !o->active || !o->ports[0] || o->awaiting || o->prepared || (!enabled && !o->visible)) continue;
        char text[32]={0};
        if (enabled) gpud_hud_text(&o->meter,now,text,sizeof(text));
        if (o->visible==enabled && !strcmp(text,o->text) && !o->meter.count) continue;
        unsigned long long at=o->swapped && now-o->swapped<GPUD_HUD_PERIOD_NS?o->swapped+GPUD_HUD_PERIOD_NS:now+GPUD_HUD_PERIOD_NS;
        if (at<due) due=at;
    }
    return due;
}
int gpud_hud_busy(void)
{
    return gpud_hud_pending() || gpud_hud_next_tick(gpud_loop_now())!=~0ULL;
}
void gpud_hud_tick(void)
{
    uint64_t now=gpud_loop_now();
    if (!gpud_display_service_owns()) return;
    for (unsigned int i=0;i<GPUD_DISPLAY_MAX_OUTPUTS;i++) {
        struct hud_output *o=&outputs[i];
        if (!o->id || !o->active || !o->ports[0] || o->awaiting || o->prepared || (o->swapped && now-o->swapped<GPUD_HUD_PERIOD_NS)) continue;
        char text[32]={0};
        if (enabled) gpud_hud_text(&o->meter,now,text,sizeof(text));
        if (o->visible==enabled && !strcmp(text,o->text)) continue;
        IOSurfaceRef back=o->surfaces[o->front^1U];
        if (IOSurfaceLock(back,0,NULL)) continue;
        int error=0;
        void *pixels=IOSurfaceGetBaseAddress(back);
        if (!pixels) error=-EIO;
        else if (enabled) error=gpud_hud_draw(pixels,o->width,o->height,(unsigned int)IOSurfaceGetBytesPerRow(back),text);
        else memset(pixels,0,IOSurfaceGetAllocSize(back));
        if (IOSurfaceUnlock(back,0,NULL) || error) continue;
        memcpy(o->text,text,sizeof(text)); o->next_visible=enabled; o->prepared=1;
    }
}
void gpud_hud_event(unsigned int id,uint64_t sequence,uint64_t timestamp,unsigned int latched)
{
    struct hud_output *o=find(id); if (!o || !o->active) return;
    if (latched && o->awaiting && (sequence>o->sequence || (!sequence && timestamp>o->swapped))) {
        o->awaiting=0; o->visible=o->next_visible; gpud_display_hud_stat(0);
    }
    uint64_t now=gpud_loop_now();
    if (o->awaiting || !o->prepared || (o->swapped && now-o->swapped<GPUD_HUD_PERIOD_NS)) return;
    int error=gpud_display_hud_swap(id,o->front^1U);
    if (error==GPUD_HUD_DEFERRED) { gpud_display_hud_stat(error); return; }
    if (error && error!=GPUD_HUD_SYNC) {
        gpud_display_hud_stat(error);
        if (!o->swap_failed)
            fprintf(stderr,"pie-gpud: HUD async swap output=%u result=%d; retry at next display event\n",id,error);
        o->swap_failed=1;
        return;
    }
    o->front^=1U; o->prepared=0; o->awaiting=1; o->swap_failed=0; o->sequence=sequence; o->swapped=gpud_loop_now();
    if (error==GPUD_HUD_SYNC) { o->awaiting=0; o->visible=o->next_visible; gpud_display_hud_stat(0); }
}
void gpud_hud_off(unsigned int id)
{
    struct hud_output *o=find(id); if (!o) return;
    o->retiring=o->retiring || o->active;
    o->active=o->visible=o->awaiting=o->prepared=0;
    o->text[0]=0; memset(&o->meter,0,sizeof(o->meter));
}
void gpud_hud_hidden(void)
{
    for (unsigned int i=0;i<GPUD_DISPLAY_MAX_OUTPUTS;i++) {
        outputs[i].visible=outputs[i].prepared=outputs[i].awaiting=0;
        memset(&outputs[i].meter,0,sizeof(outputs[i].meter));
    }
}
void gpud_hud_fini(void)
{
    for (unsigned int i=0;i<GPUD_DISPLAY_MAX_OUTPUTS;i++) dispose(&outputs[i]);
    memset(outputs,0,sizeof(outputs));
}
