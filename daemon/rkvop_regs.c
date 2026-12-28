/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include "gpud_rkvop_regs.h"
int gpud_rkvop_mode(const PIEGfxBootMode *info, struct gpud_display_mode *mode)
{
    memset(mode,0,sizeof(*mode));
    const PIEGfxDisplayAxis *h=&info->horizontal,*v=&info->vertical;
    uint64_t ht=(uint64_t)h->active+h->frontPorch+h->sync+h->backPorch;
    uint64_t vt=(uint64_t)v->active+v->frontPorch+v->sync+v->backPorch;
    unsigned int pixel=info->format==kPIEGfxConsoleXRGB8888?4:info->format==kPIEGfxConsoleRGB565?2:0;
    if (info->version!=kPIEGfxABIVersion || info->size!=sizeof(*info) ||
        info->flags!=(kPIEGfxBootModeNoIOMMU|kPIEGfxBootModeCheckedTiming) || info->reserved ||
        info->regionIndex>=256 || info->interruptIndex>=128 || !info->generation ||
        info->port!=1 || info->connector!=kPIEGfxBootConnectorDSI ||
        !info->pixelClockHz || info->pixelClockHz>600000000ULL ||
        !h->active || h->active>4096 || !v->active || v->active>2304 ||
        info->width!=h->active || info->height!=v->active || !pixel || info->stride%pixel ||
        info->stride<(uint64_t)info->width*pixel ||
        !h->frontPorch || !h->sync || !h->backPorch || !v->frontPorch || !v->sync || !v->backPorch ||
        ht>65535 || vt>65535 ||
        (info->hsyncPolarity!=kPIEGfxBootSyncPositive && info->hsyncPolarity!=kPIEGfxBootSyncNegative) ||
        (info->vsyncPolarity!=kPIEGfxBootSyncPositive && info->vsyncPolarity!=kPIEGfxBootSyncNegative)) return -EINVAL;
    mode->clock=(uint32_t)((info->pixelClockHz+500)/1000);
    mode->hdisplay=h->active; mode->hsync_start=h->active+h->frontPorch;
    mode->hsync_end=mode->hsync_start+h->sync; mode->htotal=(uint16_t)ht;
    mode->vdisplay=v->active; mode->vsync_start=v->active+v->frontPorch;
    mode->vsync_end=mode->vsync_start+v->sync; mode->vtotal=(uint16_t)vt;
    mode->vrefresh=(uint32_t)((info->pixelClockHz+ht*vt/2)/(ht*vt));
    if (!mode->clock || !mode->vrefresh) { memset(mode,0,sizeof(*mode)); return -EINVAL; }
    mode->type=8;
    mode->flags=(info->hsyncPolarity==kPIEGfxBootSyncPositive?1U:2U)|
        (info->vsyncPolarity==kPIEGfxBootSyncPositive?4U:8U);
    snprintf(mode->name,sizeof(mode->name),"%ux%u",mode->hdisplay,mode->vdisplay);
    return 0;
}
static int valid_image(const struct gpud_rkvop_image *image, const struct gpud_display_mode *mode, unsigned int hud)
{
    if (!image->enabled) return 1;
    const struct gpud_display_plane_state *s = &image->state;
    const struct gpud_surface *b = &image->surface;
    if (!b->bus || b->bus >= (1ULL << 32) || !b->length || b->length > (1ULL << 32) - b->bus ||
        b->pitch % 4 || b->pitch / 4 > 8192 || b->pitch < (uint64_t)b->width * 4 ||
        (uint64_t)b->pitch * b->height > b->length ||
        !s->src_w || !s->src_h || s->src_w > 4096 || s->src_h > 2304 ||
        s->src_x > b->width || s->src_w > b->width - s->src_x ||
        s->src_y > b->height || s->src_h > b->height - s->src_y ||
        !s->dst_w || !s->dst_h || s->dst_x < 0 || s->dst_y < 0 ||
        (uint64_t)s->dst_x + s->dst_w > mode->hdisplay || (uint64_t)s->dst_y + s->dst_h > mode->vdisplay ||
        s->alpha != 0xffffU ||
        (s->format != GPUD_DISPLAY_FOURCC_XRGB8888 && s->format != GPUD_DISPLAY_FOURCC_ARGB8888) ||
        b->format != (s->format == GPUD_DISPLAY_FOURCC_XRGB8888 ? 0x34325258U : 0x34325241U)) return 0;
    if (hud) return s->src_w == s->dst_w && s->src_h == s->dst_h && s->format == GPUD_DISPLAY_FOURCC_ARGB8888;
    return s->src_w >= 2 && s->src_h >= 2 && s->dst_w >= 2 && s->dst_h >= 2 &&
        s->src_w < s->dst_w * 2ULL && s->dst_w <= s->src_w * 8ULL &&
        s->src_h < s->dst_h * 2ULL && s->dst_h <= s->src_h * 8ULL &&
        (s->src_w <= s->dst_w || !(s->dst_w & 1));
}
static void add(struct gpud_rkvop_plan *plan, uint32_t offset, uint32_t value)
{
    plan->writes[plan->count].offset = offset;
    plan->writes[plan->count++].value = value;
}
static uint32_t scale_factor(uint32_t source, uint32_t destination)
{
    if (source == destination) return 0x1000U;
    return (uint32_t)(((uint64_t)(source - 1) << (source < destination ? 16 : 12)) / (destination - 1));
}
int gpud_rkvop_plan(struct pie_vop2_io *io, const struct gpud_display_mode *mode,
    const struct gpud_rkvop_image *images, struct gpud_rkvop_plan *plan)
{
    memset(plan, 0, sizeof(*plan));
    if (!valid_image(&images[0], mode, 0) || !valid_image(&images[1], mode, 1)) return -EINVAL;
    uint32_t overlay = io->read(io->context, PIE_VOP2_OVL_CTRL);
    add(plan, PIE_VOP2_OVL_CTRL, (overlay & ~((3U << 30) | (1U << 28) | (1U << 1))) | (1U << 30));
    add(plan, PIE_VOP2_LAYER_SEL, 0x00761032U);
    uint32_t ports = io->read(io->context, PIE_VOP2_PORT_SEL);
    add(plan, PIE_VOP2_PORT_SEL, (ports & ~0xff0f0fffU) | ((images[1].enabled ? 1U : 2U) << 28) | (1U << 24) |
        (2U << 18) | (2U << 16) | (2U << 30) | (2U << 26) | (images[1].enabled ? 0x518U : 0x508U));
    add(plan, PIE_VOP2_VP1, io->read(io->context, PIE_VOP2_VP1) & ~(1U << 15));
    for (unsigned int i = 0; i < 2; i++) {
        const struct gpud_rkvop_image *image = &images[i];
        const struct gpud_display_plane_state *s = &image->state;
        const struct gpud_surface *b = &image->surface;
        uint32_t base = i ? PIE_VOP2_SMART0 : PIE_VOP2_ESMART0;
        for (unsigned int r = 1; r < 4; r++) add(plan, base + PIE_VOP2_REGION(r), 0);
        if (!image->enabled) { add(plan, base + 0x10, 0); continue; }
        add(plan, base, 0);
        add(plan, base + 4, io->read(io->context, base + 4) & ~(1U << 31));
        uint64_t address = b->bus + (uint64_t)s->src_y * b->pitch + (uint64_t)s->src_x * 4;
        add(plan, base + 0x14, (uint32_t)address);
        add(plan, base + 0x1c, b->pitch / 4);
        add(plan, base + 0x20, (s->src_h - 1) << 16 | (s->src_w - 1));
        add(plan, base + 0x24, (s->dst_h - 1) << 16 | (s->dst_w - 1));
        add(plan, base + 0x28, (uint32_t)s->dst_y << 16 | (uint32_t)s->dst_x);
        if (!i) {
            uint32_t control = (s->src_w < s->dst_w ? 1U : s->src_w > s->dst_w ? 2U : 0U) |
                (s->src_h < s->dst_h ? 16U : s->src_h > s->dst_h ? 32U : 0U);
            add(plan, base + 0x30, control);
            add(plan, base + 0x34, scale_factor(s->src_h, s->dst_h) << 16 | scale_factor(s->src_w, s->dst_w));
            add(plan, base + 0x3c, 0);
        }
        add(plan, base + 0x10, 1);
    }
    uint32_t source = (255U << 16) | (1U << 8) | (1U << 5) | (1U << 2);
    add(plan, PIE_VOP2_MIX0, images[1].enabled ? source : 0);
    uint32_t primary_alpha = images[0].enabled && images[0].state.format == GPUD_DISPLAY_FOURCC_ARGB8888;
    add(plan, PIE_VOP2_MIX0 + 4, (255U << 16) | (3U << 5) | (primary_alpha ? 4U : 0U));
    add(plan, PIE_VOP2_MIX0 + 8, (1U << 5) | (1U << 2));
    add(plan, PIE_VOP2_MIX0 + 12, (3U << 5) | (primary_alpha ? 4U : 0U));
    for (unsigned int i = 1; i < 5; i++) add(plan, PIE_VOP2_MIX0 + i * 16, 0);
    uint32_t alpha = primary_alpha;
    add(plan, PIE_VOP2_BG1, (io->read(io->context, PIE_VOP2_BG1) & 0xff000000U) |
        (255U << 8) | (alpha ? 1U : 3U));
    add(plan, PIE_VOP2_CFG_DONE, (PIE_VOP2_DONE << 16) | PIE_VOP2_DONE);
    return plan->count <= GPUD_RKVOP_WRITES ? 0 : -E2BIG;
}
void gpud_rkvop_apply(struct pie_vop2_io *io, const struct gpud_rkvop_plan *plan)
{
    for (unsigned int i = 0; i < plan->count; i++)
        io->write(io->context, plan->writes[i].offset, plan->writes[i].value);
}
int gpud_rkvop_latched(struct pie_vop2_io *io, const struct gpud_rkvop_plan *plan)
{
    for (unsigned int i = 0; i < plan->count; i++) {
        uint32_t offset = plan->writes[i].offset, mask;
        if (offset == PIE_VOP2_PORT_SEL || offset == PIE_VOP2_LAYER_SEL ||
            offset == PIE_VOP2_ESMART0 + 0x14 || offset == PIE_VOP2_SMART0 + 0x14) mask = UINT32_MAX;
        else if (offset == PIE_VOP2_ESMART0 + 0x10 || offset == PIE_VOP2_SMART0 + 0x10) mask = 1;
        else continue;
        if ((io->read(io->context, offset) ^ plan->writes[i].value) & mask) return 0;
    }
    return 1;
}
