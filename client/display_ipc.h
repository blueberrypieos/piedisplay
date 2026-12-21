/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_DISPLAY_IPC_H
#define GPUD_DISPLAY_IPC_H
#include <errno.h>
#include <mach/mach.h>
#include <servers/bootstrap.h>
#include <stdint.h>
#include <string.h>
#include "pie/gpud_display.h"
#include "pie/gpud_client_death.h"
struct display_client { mach_port_t service, session, events; uint64_t request, generation, session_id; int dead; };
union display_reply { struct gpud_display_reply base; struct gpud_display_output_reply output;
    struct gpud_display_resources_reply resources; struct gpud_display_buffer_reply buffer;
    struct gpud_display_hud_reply hud; struct gpud_display_stats_reply stats;
    struct gpud_display_vblank_reply vblank; struct gpud_display_setting_reply setting; };
static inline void display_request(struct gpud_display_request *r,unsigned int opcode)
{
    gpud_display_request_init(r,opcode);
}
static inline size_t display_reply_size(unsigned int opcode,unsigned int result)
{
    if (result && !(opcode==GPUD_DISPLAY_GET_OUTPUT && result==GPUD_DISPLAY_ENOSPC)) return sizeof(struct gpud_display_reply);
    switch (opcode) {
    case GPUD_DISPLAY_GET_RESOURCES: return sizeof(struct gpud_display_resources_reply);
    case GPUD_DISPLAY_GET_OUTPUT: return sizeof(struct gpud_display_output_reply);
    case GPUD_DISPLAY_BUFFER_IMPORT: return sizeof(struct gpud_display_buffer_reply);
    case GPUD_DISPLAY_GET_STATS: return sizeof(struct gpud_display_stats_reply);
    case GPUD_DISPLAY_GET_VBLANK: return sizeof(struct gpud_display_vblank_reply);
    case GPUD_DISPLAY_HUD_SET: case GPUD_DISPLAY_HUD_GET: return sizeof(struct gpud_display_hud_reply);
    case GPUD_DISPLAY_MODE_GET: return sizeof(struct gpud_display_setting_reply);
    default: return sizeof(struct gpud_display_reply);
    }
}
static inline int display_call(struct display_client *c,struct gpud_display_request *r,union display_reply *reply)
{
    if (c->dead) return -ECONNRESET;
    r->request_id=++c->request; r->generation=c->generation;
    struct { union display_reply reply; mach_msg_max_trailer_t trailer; } message={0};
    struct gpud_display_reply *b=&message.reply.base;
    int error=gpud_display_exchange(c->session?c->session:c->service,r,b,sizeof(message));
    if (error) return error;
    if (b->header.msgh_size!=display_reply_size(b->opcode,b->result)) { mach_msg_destroy(&b->header); return -EIO; }
    if (!b->result && r->opcode==GPUD_DISPLAY_ACQUIRE) {
        if (!MACH_PORT_VALID(b->session.name) || b->session.disposition!=MACH_MSG_TYPE_PORT_SEND) {
            mach_msg_destroy(&b->header); return -EIO;
        }
        c->session=b->session.name; c->session_id=b->session_id; b->session.name=0;
        if (client_watch_dead(c->session,c->events)) { mach_msg_destroy(&b->header); c->dead=1; return -EIO; }
    } else if (b->session.name) { mach_msg_destroy(&b->header); return -EIO; }
    *reply=message.reply;
    mach_msg_destroy(&b->header);
    if (r->opcode==GPUD_DISPLAY_RELEASE && c->session) {
        client_watch_dead(c->session,MACH_PORT_NULL);
        mach_port_deallocate(mach_task_self(),c->session); c->session=0; c->session_id=0;
    }
    return (int)reply->base.result;
}
static inline int display_open(struct display_client *c)
{
    memset(c,0,sizeof(*c));
    if (bootstrap_look_up(bootstrap_port,GPUD_DISPLAY_SERVICE,&c->service)) return -EIO;
    if (mach_port_allocate(mach_task_self(),MACH_PORT_RIGHT_RECEIVE,&c->events)) return -EIO;
    if (mach_port_insert_right(mach_task_self(),c->events,c->events,MACH_MSG_TYPE_MAKE_SEND)) return -EIO;
    mach_port_limits_t limits={.mpl_qlimit=64};
    return mach_port_set_attributes(mach_task_self(),c->events,MACH_PORT_LIMITS_INFO,(mach_port_info_t)&limits,MACH_PORT_LIMITS_INFO_COUNT)?-EIO:0;
}
static inline void display_close(struct display_client *c)
{
    if (c->session) client_watch_dead(c->session,MACH_PORT_NULL);
    if (c->events) client_drain_notifications(c->events);
    if (c->session) mach_port_deallocate(mach_task_self(),c->session);
    if (c->events) {
        mach_port_mod_refs(mach_task_self(),c->events,MACH_PORT_RIGHT_SEND,-1);
        mach_port_mod_refs(mach_task_self(),c->events,MACH_PORT_RIGHT_RECEIVE,-1);
    }
    if (c->service) mach_port_deallocate(mach_task_self(),c->service);
    memset(c,0,sizeof(*c));
}
static inline int display_event(struct display_client *c,struct gpud_display_event *event,unsigned int timeout)
{
    if (c->dead) return -ECONNRESET;
    for (;;) {
    struct { struct gpud_display_event event; mach_msg_max_trailer_t trailer; } m={0};
    kern_return_t rc=mach_msg(&m.event.header,CLIENT_DEATH_RECEIVE,0,sizeof(m),c->events,timeout,MACH_PORT_NULL);
    if (rc==MACH_RCV_TIMED_OUT) return 0;
    if (rc) return -EIO;
    int death=client_death_notice(&m.event.header,sizeof(m),c->session);
    if (death) {
        mach_msg_destroy(&m.event.header);
        if (death==2) continue;
        if (death==1) c->dead=1;
        return death==1?-ECONNRESET:death;
    }
    int valid=m.event.header.msgh_size==sizeof(m.event) && m.event.header.msgh_id==GPUD_DISPLAY_EVENT_ID &&
        !(m.event.header.msgh_bits&MACH_MSGH_BITS_COMPLEX) && m.event.version==1 && m.event.session_id==c->session_id;
    if (valid) *event=m.event;
    mach_msg_destroy(&m.event.header); return valid?1:-EIO;
    }
}
#endif
