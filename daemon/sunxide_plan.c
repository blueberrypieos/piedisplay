/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include "gpud_sunxide.h"
int gpud_sunxide_mode(const PIEGfxBootMode *b, struct gpud_display_mode *m)
{
    memset(m,0,sizeof(*m));
    const PIEGfxDisplayAxis *h=&b->horizontal,*v=&b->vertical;
    if (b->version!=kPIEGfxABIVersion || b->size!=sizeof(*b) ||
        b->flags!=(kPIEGfxBootModeNoIOMMU|kPIEGfxBootModeCheckedTiming) || b->reserved ||
        b->regionIndex>=256 || b->interruptIndex>=128 || !b->generation ||
        !PIEGfxDE33BootModeQualified(b)) return -EINVAL;
    m->clock=(uint32_t)(b->pixelClockHz/1000);
    m->hdisplay=h->active; m->hsync_start=h->active+h->frontPorch;
    m->hsync_end=m->hsync_start+h->sync; m->htotal=m->hsync_end+h->backPorch;
    m->vdisplay=v->active; m->vsync_start=v->active+v->frontPorch;
    m->vsync_end=m->vsync_start+v->sync; m->vtotal=m->vsync_end+v->backPorch;
    uint64_t frame=(uint64_t)m->htotal*m->vtotal;
    m->vrefresh=(uint32_t)((b->pixelClockHz+frame/2)/frame);
    if (frame*1000000ULL/m->clock!=kPIEGfxDE33FrameNanoseconds) { memset(m,0,sizeof(*m)); return -EINVAL; }
    m->type=8; m->flags=1U|4U;
    snprintf(m->name,sizeof(m->name),"%ux%u",m->hdisplay,m->vdisplay);
    return 0;
}
int gpud_sunxide_info(const PIEGfxInfoExtended *info, PIEGfxTarget *out)
{
    memset(out,0,sizeof(*out));
    const uint32_t ready=kPIEGfxTargetAvailable|kPIEGfxTargetRetirementReady|kPIEGfxTargetReachVerified;
    if (info->version!=kPIEGfxInfoExtendedVersion || info->size!=sizeof(*info) || info->soc!=kPIEGfxSoCH700 ||
        info->targetCount>kPIEGfxExtendedTargetCount || !(info->extensions&kPIEGfxExtensionDE33) ||
        !(info->conditions&kPIEGfxConditionConsoleRecovery)) return -ENODEV;
    int found=-ENODEV;
    unsigned int seen=0;
    for (unsigned int i=0;i<info->targetCount;i++) {
        const PIEGfxTarget *t=&info->targets[i];
        if (t->device!=kPIEGfxTargetDE33) continue;
        if (seen++) { memset(out,0,sizeof(*out)); return -EINVAL; }
        found=t->roles==kPIEGfxRoleDisplay && (t->flags&ready)==ready && t->dmaAddressMask==GPUD_SUNXIDE_DMA_END-1U &&
            t->coherency==kPIEGfxNoncoherent ? 0 : -ENODEV;
        if (!found) *out=*t;
    }
    return found;
}
int gpud_sunxide_state_valid(const PIEGfxDE33State *s, uint64_t generation)
{
    return s->version==kPIEGfxDE33Version && s->size==sizeof(*s) && s->generation==generation &&
        s->frameNanoseconds==kPIEGfxDE33FrameNanoseconds && s->applied>=s->retired;
}
static int source_plane(const struct gpud_display_plane_state *p, const struct gpud_sunxide_source *b, PIEGfxDE33Plane *out)
{
    memset(out,0,sizeof(*out));
    if (!b->handle || !b->bus || b->format!=p->format || b->pitch%4 || b->pitch>kPIEGfxDE33MaxPitch ||
        !p->src_w || !p->src_h || p->src_w!=p->dst_w || p->src_h!=p->dst_h ||
        p->src_x>b->width || p->src_w>b->width-p->src_x || p->src_y>b->height || p->src_h>b->height-p->src_y ||
        (uint64_t)p->src_w*4U>b->pitch || p->dst_x<0 || p->dst_y<0 ||
        (uint64_t)p->dst_x+p->dst_w>kPIEGfxDE33Width || (uint64_t)p->dst_y+p->dst_h>kPIEGfxDE33Height) return -EINVAL;
    uint64_t offset=(uint64_t)p->src_y*b->pitch+(uint64_t)p->src_x*4U;
    uint64_t end=offset+(uint64_t)b->pitch*(p->src_h-1U)+(uint64_t)p->src_w*4U;
    if (end>b->length || b->bus<GPUD_SUNXIDE_DMA_START || b->bus>=GPUD_SUNXIDE_DMA_END ||
        end>GPUD_SUNXIDE_DMA_END-b->bus) return -EINVAL;
    *out=(PIEGfxDE33Plane){.flags=kPIEGfxDE33PlaneEnabled,.handle=b->handle,.offset=offset,.pitch=b->pitch,
        .format=p->format,.width=p->src_w,.height=p->src_h,.x=(uint32_t)p->dst_x,.y=(uint32_t)p->dst_y};
    return 0;
}
int gpud_sunxide_check(const struct gpud_display_state *s, const struct gpud_display_mode *mode,
    const struct gpud_sunxide_source *sources, struct gpud_sunxide_scene *scene)
{
    memset(scene,0,sizeof(*scene));
    if (s->output_id!=GPUD_SUNXIDE_OUTPUT || s->enabled!=1 || !s->count || s->count>2 ||
        memcmp(&s->mode,mode,sizeof(*mode))) return -EINVAL;
    unsigned int seen=0;
    for (unsigned int i=0;i<s->count;i++) {
        const struct gpud_display_plane_state *p=&s->planes[i];
        unsigned int slot=p->plane_id==GPUD_SUNXIDE_PRIMARY?0U:p->plane_id==GPUD_SUNXIDE_OVERLAY?1U:2U;
        if (slot>1 || (seen&(1U<<slot)) || p->output_id!=GPUD_SUNXIDE_OUTPUT ||
            (p->flags&~GPUD_DISPLAY_STATE_DIRECT) || p->alpha!=65535) goto fail;
        if (slot==0 && (p->format!=GPUD_DISPLAY_FOURCC_XRGB8888 || p->dst_x || p->dst_y ||
            p->dst_w!=kPIEGfxDE33Width || p->dst_h!=kPIEGfxDE33Height)) goto fail;
        if (slot==1 && p->format!=GPUD_DISPLAY_FOURCC_XRGB8888 && p->format!=GPUD_DISPLAY_FOURCC_ARGB8888) goto fail;
        if (source_plane(p,&sources[i],&scene->planes[slot])) goto fail;
        seen|=1U<<slot;
    }
    if (seen&1U) return 0;
fail:
    memset(scene,0,sizeof(*scene));
    return -EINVAL;
}
int gpud_sunxide_hud_plane(const struct gpud_sunxide_source *b, const struct gpud_display_mode *mode, PIEGfxDE33Plane *out)
{
    struct gpud_display_plane_state p={.plane_id=GPUD_SUNXIDE_HUD,.output_id=GPUD_SUNXIDE_OUTPUT,
        .format=GPUD_DISPLAY_FOURCC_ARGB8888,.src_w=kPIEGfxDE33HUDWidth,.src_h=kPIEGfxDE33HUDHeight,
        .dst_x=(int32_t)mode->hdisplay-(int32_t)kPIEGfxDE33HUDWidth,.dst_w=kPIEGfxDE33HUDWidth,
        .dst_h=kPIEGfxDE33HUDHeight,.alpha=65535};
    if (mode->hdisplay!=kPIEGfxDE33Width || b->width!=kPIEGfxDE33HUDWidth || b->height!=kPIEGfxDE33HUDHeight) {
        memset(out,0,sizeof(*out)); return -EINVAL;
    }
    return source_plane(&p,b,out);
}
void gpud_sunxide_plan(const struct gpud_sunxide_scene *scene, const PIEGfxDE33Plane *hud, uint64_t token,
    uint64_t generation, uint64_t ownership, uint32_t revision, unsigned int hud_only, PIEGfxDE33Plan *plan)
{
    memset(plan,0,sizeof(*plan));
    plan->version=kPIEGfxDE33Version; plan->size=sizeof(*plan);
    plan->token=token; plan->generation=generation; plan->ownership=ownership;
    plan->flags=hud_only?kPIEGfxDE33PlanHUDOnly:0; plan->hudRevision=revision;
    if (!hud_only) {
        plan->planes[kPIEGfxDE33PlanePrimary]=scene->planes[0];
        plan->planes[kPIEGfxDE33PlaneOverlay]=scene->planes[1];
    }
    if (hud) plan->planes[kPIEGfxDE33PlaneHUD]=*hud;
}
int gpud_sunxide_planes(unsigned int first, struct gpud_display_plane *planes, unsigned int *count)
{
    static const struct gpud_display_plane all[GPUD_SUNXIDE_PLANES]={
        { .id=GPUD_SUNXIDE_PRIMARY, .type=GPUD_DISPLAY_PLANE_PRIMARY, .zpos=0, .output_count=1, .format_count=1,
          .max_width=kPIEGfxDE33Width, .max_height=kPIEGfxDE33Height, .min_scale=65536, .max_scale=65536,
          .min_alpha=65535, .max_alpha=65535, .possible_outputs={GPUD_SUNXIDE_OUTPUT}, .name="UI6",
          .formats={{.fourcc=GPUD_DISPLAY_FOURCC_XRGB8888}} },
        { .id=GPUD_SUNXIDE_OVERLAY, .type=GPUD_DISPLAY_PLANE_OVERLAY, .zpos=1, .output_count=1, .format_count=2,
          .max_width=kPIEGfxDE33Width, .max_height=kPIEGfxDE33Height, .min_scale=65536, .max_scale=65536,
          .min_alpha=65535, .max_alpha=65535, .possible_outputs={GPUD_SUNXIDE_OUTPUT}, .name="UI7",
          .formats={{.fourcc=GPUD_DISPLAY_FOURCC_XRGB8888},{.fourcc=GPUD_DISPLAY_FOURCC_ARGB8888}} },
        { .id=GPUD_SUNXIDE_HUD, .type=GPUD_DISPLAY_PLANE_HUD, .zpos=2,
          .flags=GPUD_DISPLAY_PLANE_RESERVED|GPUD_DISPLAY_PLANE_CAN_ALPHA, .output_count=1, .format_count=1,
          .max_width=kPIEGfxDE33HUDWidth, .max_height=kPIEGfxDE33HUDHeight, .min_scale=65536, .max_scale=65536,
          .min_alpha=65535, .max_alpha=65535, .possible_outputs={GPUD_SUNXIDE_OUTPUT}, .name="UI8",
          .formats={{.fourcc=GPUD_DISPLAY_FOURCC_ARGB8888}} },
    };
    *count=GPUD_SUNXIDE_PLANES;
    if (first>GPUD_SUNXIDE_PLANES) return -EINVAL;
    for (unsigned int i=first;i<GPUD_SUNXIDE_PLANES;i++) planes[i-first]=all[i];
    return 0;
}
void gpud_sunxide_output(const struct gpud_display_mode *mode, struct gpud_display_output *output)
{
    memset(output,0,sizeof(*output));
    output->id=output->connection=output->enabled=output->mode_count=1;
    memcpy(output->name,"RGB-1",sizeof("RGB-1"));
    output->modes[0]=output->current_mode=*mode;
}
uint64_t gpud_sunxide_present_time(const PIEGfxDE33State *s, uint64_t frame_time_ns)
{
    uint64_t late=s->frame>s->appliedFrame?s->frame-s->appliedFrame:0;
    uint64_t back=late*s->frameNanoseconds;
    return frame_time_ns>back?frame_time_ns-back:0;
}
