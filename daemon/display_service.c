/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_traps.h>
#include <servers/bootstrap.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "gpud.h"
#include "gpud_darwin.h"
#include "gpud_access.h"
#include "gpud_display_backend.h"
#include "gpud_display_policy.h"
#include "gpud_death.h"
#include "gpud_loop.h"
#include "gpud_hud.h"
#include "gpud_bootfb.h"
#include "gpud_timeline.h"
#include "gpud_display_schedule.h"
#include "gpud_settings.h"
static mach_port_t service_port, port_set, owner_port, session_port;
static audit_token_t owner_audit;
static uint32_t authorized_pid,authorized_pidversion;
static uint64_t session, next_session;
static int failed,recovering,poll_logged;
static unsigned long long pending_hotplug,owner_generation;
static struct { uint32_t id, armed; uint64_t sequence, timestamp, target, refresh; } clocks[GPUD_DISPLAY_MAX_OUTPUTS];
int gpud_display_unrecovered(void)
{
    const PIEGfxInfo *info=gpud_device_info();
    return gpud_display_unrecovered_policy(info->soc,info->conditions);
}
static unsigned int wire_error(int error)
{
    unsigned int v=error<0?(unsigned int)-error:(unsigned int)error;
    if (v==95) return GPUD_DISPLAY_ENOTSUP;
    if (v==89 || v==125) return GPUD_DISPLAY_ECANCELED;
    if (v==60 || v==110) return GPUD_DISPLAY_ETIMEDOUT;
    if (v==70 || v==116) return GPUD_DISPLAY_ESTALE;
    if (v==11 || v==35) return GPUD_DISPLAY_EBUSY;
    switch (v) {
    case 0: case 1: case 2: case 5: case 7: case 12: case 13: case 16: case 19: case 22:
    case 28: case 45: case 93: return v;
    default: return GPUD_DISPLAY_EIO;
    }
}
static int zero_bytes(const void *data,size_t count)
{
    const unsigned char *p=data;
    while (count--) if (*p++) return 0;
    return 1;
}
static int owner(const struct gpud_display_request *request,const audit_token_t *audit)
{ return session_port && request->header.msgh_local_port==session_port && audit && !memcmp(audit,&owner_audit,sizeof(*audit)); }
static int authorize(int32_t pid)
{
    audit_token_t token={0};
    if (pid) {
        mach_port_t task=MACH_PORT_NULL;
        mach_msg_type_number_t count=TASK_AUDIT_TOKEN_COUNT;
        kern_return_t error=task_name_for_pid(mach_task_self(),pid,&task);
        if (error || !MACH_PORT_VALID(task)) return -ENOENT;
        error=task_info(task,TASK_AUDIT_TOKEN,(task_info_t)&token,&count);
        mach_port_deallocate(mach_task_self(),task);
        if (error || count!=TASK_AUDIT_TOKEN_COUNT || token.val[5]!=(uint32_t)pid) return -EIO;
    }
    authorized_pid=token.val[5];
    authorized_pidversion=0;
    fprintf(stderr,"pie-gpud: display authorize pid=%u\n",authorized_pid);
    return 0;
}
static unsigned int validate(const struct gpud_display_request *r)
{
    if (r->header.msgh_id!=GPUD_DISPLAY_REQUEST_ID || r->header.msgh_size!=sizeof(*r) ||
        !(r->header.msgh_bits&MACH_MSGH_BITS_COMPLEX) || r->body.msgh_descriptor_count!=GPUD_DISPLAY_PORTS ||
        MACH_MSGH_BITS_REMOTE(r->header.msgh_bits)!=MACH_MSG_TYPE_PORT_SEND_ONCE) return GPUD_DISPLAY_EINVAL;
    if (r->version!=GPUD_DISPLAY_VERSION) return GPUD_DISPLAY_EVERSION;
    if (r->reserved || r->opcode<GPUD_DISPLAY_HELLO || r->opcode>GPUD_DISPLAY_MODE_SET) return GPUD_DISPLAY_EINVAL;
    unsigned int mask=r->opcode==GPUD_DISPLAY_ATOMIC?GPUD_DISPLAY_TEST_ONLY|GPUD_DISPLAY_ALLOW_MODESET:
        r->opcode==GPUD_DISPLAY_ACQUIRE?GPUD_DISPLAY_ALLOW_UNRECOVERED:0;
    if (r->flags&~mask) return GPUD_DISPLAY_EINVAL;
    size_t used=0;
    switch (r->opcode) {
    case GPUD_DISPLAY_GET_RESOURCES:
        used=sizeof(r->data.resources);
        if (!r->data.resources.count || r->data.resources.count>GPUD_DISPLAY_MAX_PLANES) return GPUD_DISPLAY_EINVAL;
        break;
    case GPUD_DISPLAY_GET_OUTPUT: used=sizeof(r->data.output); break;
    case GPUD_DISPLAY_BUFFER_IMPORT: used=sizeof(r->data.layout); break;
    case GPUD_DISPLAY_BUFFER_RELEASE: used=sizeof(r->data.buffer); break;
    case GPUD_DISPLAY_HUD_SET:
        used=sizeof(r->data.hud); if (r->data.hud.enabled>1) return GPUD_DISPLAY_EINVAL; break;
    case GPUD_DISPLAY_MODE_GET:
        used=sizeof(r->data.mode);
        if (r->generation || r->data.mode.reserved || !zero_bytes(r->data.mode.output,sizeof(r->data.mode.output)) ||
            !zero_bytes(&r->data.mode.mode,sizeof(r->data.mode.mode))) return GPUD_DISPLAY_EINVAL;
        break;
    case GPUD_DISPLAY_MODE_SET:
        used=sizeof(r->data.mode);
        if (r->generation || r->data.mode.index || r->data.mode.reserved ||
            !gpud_settings_name_valid(r->data.mode.output,sizeof(r->data.mode.output)) ||
            !zero_bytes(r->data.mode.output+strlen(r->data.mode.output),sizeof(r->data.mode.output)-strlen(r->data.mode.output)) ||
            !gpud_settings_mode_valid(&r->data.mode.mode)) return GPUD_DISPLAY_EINVAL;
        break;
    case GPUD_DISPLAY_AUTHORIZE:
        used=sizeof(r->data.authorize);
        if (r->generation || r->data.authorize.pid<0) return GPUD_DISPLAY_EINVAL;
        break;
    case GPUD_DISPLAY_VBLANK_ARM: case GPUD_DISPLAY_GET_VBLANK:
        used=sizeof(r->data.vblank); if (r->data.vblank.reserved) return GPUD_DISPLAY_EINVAL; break;
    case GPUD_DISPLAY_ATOMIC: {
        const struct gpud_display_atomic *a=&r->data.atomic;
        if (a->reserved || a->pad || a->enabled>1 || a->plane_count>GPUD_DISPLAY_MAX_PLANES ||
            (!a->enabled && a->plane_count)) return GPUD_DISPLAY_EINVAL;
        used=sizeof(*a);
        for (unsigned int i=0;i<a->plane_count;i++) {
            const struct gpud_display_atomic_plane *p=&a->planes[i];
            if (!p->plane_id || !p->buffer || !p->src_w || !p->src_h || !p->dst_w || !p->dst_h ||
                p->alpha>65535 || (p->flags&~(GPUD_DISPLAY_STATE_DIRECT|GPUD_DISPLAY_STATE_MATRIX_MASK|GPUD_DISPLAY_STATE_RANGE_FULL)) ||
                (p->flags&GPUD_DISPLAY_STATE_MATRIX_MASK)>GPUD_DISPLAY_STATE_MATRIX_BT2020 ||
                (!!p->acquire_value != !!r->ports[GPUD_DISPLAY_ACQUIRE_PORT+i].name)) return GPUD_DISPLAY_EINVAL;
            for (unsigned int j=0;j<i;j++) if (p->plane_id==a->planes[j].plane_id) return GPUD_DISPLAY_EINVAL;
        }
        if (!zero_bytes(a->planes+a->plane_count,(GPUD_DISPLAY_MAX_PLANES-a->plane_count)*sizeof(a->planes[0])) ||
            (!!a->release_value != !!r->ports[GPUD_DISPLAY_RELEASE_PORT].name)) return GPUD_DISPLAY_EINVAL;
        break;
    }
    default: break;
    }
    if (!zero_bytes((const char *)&r->data+used,sizeof(r->data)-used)) return GPUD_DISPLAY_EINVAL;
    for (unsigned int i=0;i<GPUD_DISPLAY_PORTS;i++) {
        const mach_msg_port_descriptor_t *p=&r->ports[i];
        if (p->type!=MACH_MSG_PORT_DESCRIPTOR || p->pad1 || p->pad2 ||
            (p->name && (!MACH_PORT_VALID(p->name) || p->disposition!=MACH_MSG_TYPE_PORT_SEND))) return GPUD_DISPLAY_EINVAL;
        int allowed=(i==0 && r->opcode==GPUD_DISPLAY_ACQUIRE) ||
            (i==1 && r->opcode==GPUD_DISPLAY_BUFFER_IMPORT) ||
            (r->opcode==GPUD_DISPLAY_ATOMIC && ((i>=GPUD_DISPLAY_ACQUIRE_PORT &&
            i<GPUD_DISPLAY_ACQUIRE_PORT+r->data.atomic.plane_count) || i==GPUD_DISPLAY_RELEASE_PORT));
        if (p->name && !allowed) return GPUD_DISPLAY_EINVAL;
    }
    if ((r->opcode==GPUD_DISPLAY_ACQUIRE && !MACH_PORT_VALID(r->ports[0].name)) ||
        (r->opcode==GPUD_DISPLAY_BUFFER_IMPORT && !MACH_PORT_VALID(r->ports[1].name))) return GPUD_DISPLAY_EINVAL;
    return 0;
}
static int send_event(unsigned int kind,unsigned int reason,unsigned int result,const struct gpud_display_update *u)
{
    if (!owner_port) return 0;
    struct gpud_display_event e={.header={.msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,0),
        .msgh_remote_port=owner_port,.msgh_size=sizeof(e),.msgh_id=GPUD_DISPLAY_EVENT_ID},
        .version=1,.kind=kind,.session_id=session,.reason=reason,.result=result};
    if (u) { e.output_id=u->output_id; e.cookie=u->cookie; e.sequence=u->sequence;
        e.timestamp_ns=u->timestamp_ns; e.generation=u->generation; e.refresh_ns=u->refresh_ns; e.flags=u->flags;
        if (u->kind==GPUD_DISPLAY_BUFFER_IDLE) { e.buffer=(uint32_t)u->cookie; e.cookie=0; } }
    kern_return_t error=mach_msg(&e.header,MACH_SEND_MSG|MACH_SEND_TIMEOUT,sizeof(e),0,MACH_PORT_NULL,0,MACH_PORT_NULL);
    if (error==MACH_SEND_TIMED_OUT) mach_msg_destroy(&e.header);
    if (error) return -EIO;
    return 0;
}
static int restore_console(void)
{
    struct gpud_display_update waiting;
    while (gpud_display_cancel_waiting(&waiting)) {}
    int error=gpud_display_close();
    recovering=error==-EINPROGRESS || (error==-EBUSY && !gpud_display_release_terminal());
    if (error==-EINPROGRESS) error=-EBUSY;
    if (error && !recovering) failed=error;
    return error;
}
static void finish_recovery(void)
{
    gpud_display_schedule_close(); gpud_hud_hidden(); gpud_hud_fini();
}
static int retry_recovery(void)
{
    if (!recovering) return failed;
    struct gpud_display_update update;
    int error=gpud_display_schedule_poll(&update);
    if (error<0) { failed=error; recovering=0; return error; }
    error=restore_console();
    if (!error) finish_recovery();
    return error;
}
static int take_back(unsigned int reason)
{
    if (!session_port) return 0;
    for (unsigned int i=0;i<GPUD_DISPLAY_MAX_OUTPUTS;i++)
        if (clocks[i].armed) gpud_display_vblank_arm(clocks[i].id,0,0);
    gpud_display_schedule_revoke();
    struct gpud_display_update cancelled;
    while (gpud_display_cancel_waiting(&cancelled)) send_event(GPUD_DISPLAY_DISCARDED,reason,GPUD_DISPLAY_ECANCELED,&cancelled);
    int error=restore_console();
    fprintf(stderr,"pie-gpud: display revoke session=%llu reason=%u recovery=%d\n",(unsigned long long)session,reason,error);
    while (gpud_display_cancel_pending(&cancelled,!error)) send_event(GPUD_DISPLAY_DISCARDED,reason,error && error!=-EBUSY?wire_error(error):GPUD_DISPLAY_ECANCELED,&cancelled);
    if (!error) finish_recovery();
    send_event(GPUD_DISPLAY_REVOKED,reason,wire_error(error),NULL);
    gpud_death_unwatch(session_port,GPUD_DEATH_NO_SENDERS,GPUD_LOOP_DISPLAY);
    gpud_loop_remove(GPUD_LOOP_DISPLAY,session_port);
    mach_port_mod_refs(mach_task_self(),session_port,MACH_PORT_RIGHT_RECEIVE,-1);
    mach_port_deallocate(mach_task_self(),owner_port);
    session_port=owner_port=0; session=0;
    memset(clocks,0,sizeof(clocks)); pending_hotplug=owner_generation=0;
    return error;
}
static void incoming_request(void *,void *,const void *);
static int attach_owner(const struct gpud_display_request *r,const audit_token_t *audit)
{
    mach_port_t receive=0;
    kern_return_t error=mach_port_allocate(mach_task_self(),MACH_PORT_RIGHT_RECEIVE,&receive);
    if (!error) error=mach_port_insert_right(mach_task_self(),receive,receive,MACH_MSG_TYPE_MAKE_SEND);
    if (!error) error=gpud_loop_source(GPUD_LOOP_DISPLAY,receive,incoming_request,NULL);
    if (!error) error=gpud_death_watch(receive,GPUD_DEATH_NO_SENDERS,GPUD_LOOP_DISPLAY);
    if (!error) error=mach_port_mod_refs(mach_task_self(),r->ports[0].name,MACH_PORT_RIGHT_SEND,1);
    if (error) {
        gpud_death_unwatch(receive,GPUD_DEATH_NO_SENDERS,GPUD_LOOP_DISPLAY);
        gpud_loop_remove(GPUD_LOOP_DISPLAY,receive);
        if (receive) { mach_port_mod_refs(mach_task_self(),receive,MACH_PORT_RIGHT_SEND,-1);
            mach_port_mod_refs(mach_task_self(),receive,MACH_PORT_RIGHT_RECEIVE,-1); }
        return -EIO;
    }
    session_port=receive; owner_port=r->ports[0].name; owner_audit=*audit;
    session=++next_session; if (!session) session=++next_session;
    return 0;
}
int gpud_display_port_retain(unsigned int port)
{ return mach_port_mod_refs(mach_task_self(),port,MACH_PORT_RIGHT_SEND,1)?-EINVAL:0; }
void gpud_display_port_release(unsigned int port) { mach_port_deallocate(mach_task_self(),port); }
static void drain_deaths(void)
{
    unsigned int port,kind;
    while (gpud_death_take(GPUD_LOOP_DISPLAY,&port,&kind))
        if (port==session_port && kind==GPUD_DEATH_NO_SENDERS) take_back(GPUD_DISPLAY_CLIENT_DIED);
}
static int abandoned(void)
{
    mach_port_status_t status;
    mach_msg_type_number_t count=MACH_PORT_RECEIVE_STATUS_COUNT;
    return session_port && !mach_port_get_attributes(mach_task_self(),session_port,MACH_PORT_RECEIVE_STATUS,
        (mach_port_info_t)&status,&count) && !status.mps_srights;
}
static void incoming_request(void *context,void *message,const void *identity)
{
    (void)context;
    drain_deaths(); retry_recovery();
    struct gpud_display_request *r=message;
    const audit_token_t *audit=identity;
    if (r->header.msgh_size==sizeof(*r)) gpud_loop_request(GPUD_LOOP_DISPLAY,r->opcode);
    union { struct gpud_display_reply base; struct gpud_display_resources_reply resources;
        struct gpud_display_output_reply output; struct gpud_display_stats_reply stats;
        struct gpud_display_hud_reply hud; struct gpud_display_buffer_reply buffer;
        struct gpud_display_vblank_reply vblank; struct gpud_display_setting_reply setting; } reply={0};
    struct gpud_display_reply *b=&reply.base;
    *b=(struct gpud_display_reply){.version=1,.capabilities=gpud_display_capabilities(),
        .recovery=gpud_display_recovery_ready()?GPUD_DISPLAY_RECOVERY_CONSOLE:GPUD_DISPLAY_RECOVERY_NONE,
        .max_outputs=GPUD_DISPLAY_MAX_OUTPUTS,.max_planes=GPUD_DISPLAY_MAX_PLANES,
        .max_buffers=GPUD_DISPLAY_MAX_BUFFERS,.buffer_byte_limit=GPUD_DISPLAY_BUFFER_BYTES};
    if (failed) b->capabilities&=~GPUD_DISPLAY_CAP_AVAILABLE;
    uint64_t acquired_session=0;
    size_t size=sizeof(*b);
    if (r->header.msgh_size==sizeof(*r)) { b->opcode=r->opcode; b->request_id=r->request_id; }
    int open_read=audit && r->header.msgh_size==sizeof(*r) && (r->opcode==GPUD_DISPLAY_MODE_GET || r->opcode==GPUD_DISPLAY_MODE_SET);
    b->result=open_read || gpud_video_authorized(audit)?validate(r):GPUD_DISPLAY_EACCES;
    if (b->result) goto respond;
    if (r->opcode==GPUD_DISPLAY_MODE_SET && audit->val[1]) { b->result=GPUD_DISPLAY_EPERM; goto respond; }
    int is_owner=owner(r,audit),admin=audit && !audit->val[1],error=0;
    int needs_owner=r->opcode==GPUD_DISPLAY_RELEASE || r->opcode==GPUD_DISPLAY_BUFFER_IMPORT ||
        r->opcode==GPUD_DISPLAY_BUFFER_RELEASE || r->opcode==GPUD_DISPLAY_ATOMIC || r->opcode==GPUD_DISPLAY_VBLANK_ARM;
    int owner_or_admin=r->opcode==GPUD_DISPLAY_GET_STATS || r->opcode==GPUD_DISPLAY_HUD_SET || r->opcode==GPUD_DISPLAY_HUD_GET;
    if ((needs_owner && !is_owner) || (owner_or_admin && !is_owner && !admin) ||
        (r->opcode==GPUD_DISPLAY_AUTHORIZE && !admin)) {
        b->result=GPUD_DISPLAY_EACCES; goto respond;
    }
    if (r->opcode==GPUD_DISPLAY_HELLO || r->opcode==GPUD_DISPLAY_GET_RESOURCES || r->opcode==GPUD_DISPLAY_GET_OUTPUT ||
        r->opcode==GPUD_DISPLAY_MODE_GET || (r->opcode==GPUD_DISPLAY_MODE_SET && r->data.mode.mode.width)) {
        if (r->opcode==GPUD_DISPLAY_MODE_GET && !gpud_video_authorized(audit))
            error=recovering?-EBUSY:failed || !gpud_display_prepared()?-ENODEV:0;
        else error=failed?failed:recovering?-EBUSY:gpud_display_prepare();
        if (error) { b->result=wire_error(error); goto respond; }
    }
    b->generation=gpud_display_generation();
    if (r->opcode==GPUD_DISPLAY_GET_OUTPUT || r->opcode==GPUD_DISPLAY_BUFFER_IMPORT || r->opcode==GPUD_DISPLAY_ATOMIC ||
        (r->opcode==GPUD_DISPLAY_GET_RESOURCES && r->generation)) {
        if (r->generation!=b->generation) { b->result=GPUD_DISPLAY_ESTALE; goto respond; }
    }
    switch (r->opcode) {
    case GPUD_DISPLAY_HELLO: break;
    case GPUD_DISPLAY_AUTHORIZE:
        if (abandoned()) take_back(GPUD_DISPLAY_CLIENT_DIED);
        error=r->data.authorize.pid && gpud_display_restarting()?-EBUSY:authorize(r->data.authorize.pid);
        break;
    case GPUD_DISPLAY_ACQUIRE:
        if (!admin && (!authorized_pid || audit->val[5]!=authorized_pid ||
                       (authorized_pidversion && audit->val[7]!=authorized_pidversion))) {
            error=-EACCES; break;
        }
        if (session_port) { error=-EBUSY; break; }
        if (failed) { error=failed; break; }
        if (recovering) { error=-EBUSY; break; }
        if (!gpud_display_available()) { error=-ENODEV; break; }
        if (!b->recovery && !(r->flags&GPUD_DISPLAY_ALLOW_UNRECOVERED)) { error=-ENOTSUP; break; }
        error=gpud_display_acquire();
        if (error && gpud_display_release_terminal()) {
            int restored=restore_console(); b->recovery_result=wire_error(restored);
            if (!restored) finish_recovery();
        }
        if (!error) {
            b->generation=gpud_display_generation();
            error=attach_owner(r,audit);
            if (error) { int restored=restore_console(); b->recovery_result=wire_error(restored); if (!restored) finish_recovery(); }
        }
        if (!error) {
            acquired_session=session; b->session.name=session_port; b->session.disposition=MACH_MSG_TYPE_MOVE_SEND; b->session_id=session;
            owner_generation=b->generation;
            if (!admin && !authorized_pidversion) authorized_pidversion=audit->val[7];
            if (pending_hotplug<=owner_generation) pending_hotplug=0;
        }
        break;
    case GPUD_DISPLAY_RELEASE:
        error=take_back(GPUD_DISPLAY_RELEASED); b->recovery_result=wire_error(error); break;
    case GPUD_DISPLAY_GET_RESOURCES: {
        struct gpud_display_resources_reply *p=&reply.resources;
        struct gpud_display_plane old[GPUD_DISPLAY_MAX_PLANES]; unsigned int total=0;
        error=gpud_display_planes(r->data.resources.first,old,&total); if (error) break;
        p->plane_count=total; p->first=r->data.resources.first;
        if (p->first>total) { error=-EINVAL; break; }
        p->count=total-p->first; if (p->count>r->data.resources.count) p->count=r->data.resources.count;
        p->next=p->first+p->count;
        memcpy(p->planes,old,p->count*sizeof(old[0]));
        for (unsigned int i=0;i<GPUD_DISPLAY_MAX_OUTPUTS;i++) {
            struct gpud_display_output out; unsigned int count; unsigned long long generation;
            int rc=gpud_display_outputs(i,&out,&count,&generation); if ((rc && rc!=-ENOSPC) || i>=count) break;
            p->outputs[p->output_count++]=out.id;
        }
        size=sizeof(*p); break;
    }
    case GPUD_DISPLAY_GET_OUTPUT: {
        unsigned int count; unsigned long long generation;
        error=-ENOENT;
        for (unsigned int i=0;i<GPUD_DISPLAY_MAX_OUTPUTS;i++) {
            int rc=gpud_display_outputs(i,&reply.output.output,&count,&generation);
            if (i>=count) break;
            if (reply.output.output.id==r->data.output.id) { error=rc; break; }
        }
        if (!error) {
            struct gpud_settings settings;
            gpud_settings_get(&settings);
            gpud_settings_output_apply(&reply.output.output,&settings,
                session_port?-1:gpud_settings_changed(reply.output.output.name));
        }
        if (!error || error==-ENOSPC) size=sizeof(reply.output);
        break;
    }
    case GPUD_DISPLAY_BUFFER_IMPORT: {
        unsigned long long length=0;
        error=gpud_display_import(r->ports[1].name,&r->data.layout,&reply.buffer.handle,&length); reply.buffer.bytes=length; if (!error) size=sizeof(reply.buffer); break; }
    case GPUD_DISPLAY_BUFFER_RELEASE:
        error=gpud_display_buffer_release(r->data.buffer.handle); break;
    case GPUD_DISPLAY_ATOMIC: error=gpud_display_atomic(r); break;
    case GPUD_DISPLAY_VBLANK_ARM: case GPUD_DISPLAY_GET_VBLANK: {
        if (!(b->capabilities&GPUD_DISPLAY_CAP_VBLANK)) { error=-ENOTSUP; break; }
        unsigned int i;
        for (i=0;i<GPUD_DISPLAY_MAX_OUTPUTS;i++) if (!clocks[i].id || clocks[i].id==r->data.vblank.output_id) break;
        if (i==GPUD_DISPLAY_MAX_OUTPUTS) { error=-ENOSPC; break; }
        unsigned long long seq=0,stamp=0,refresh=0;
        error=gpud_display_vblank(r->data.vblank.output_id,&seq,&stamp,&refresh); if (error) break;
        clocks[i].id=r->data.vblank.output_id; clocks[i].sequence=seq; clocks[i].timestamp=stamp; clocks[i].refresh=refresh;
        if (r->opcode==GPUD_DISPLAY_VBLANK_ARM) {
            unsigned long long target=r->data.vblank.sequence?r->data.vblank.sequence:seq+1;
            error=gpud_display_vblank_arm(clocks[i].id,target,0);
            if (!error) { clocks[i].armed=1; clocks[i].target=target; }
        }
        else { reply.vblank.sequence=seq; reply.vblank.timestamp_ns=stamp; reply.vblank.refresh_ns=refresh; size=sizeof(reply.vblank); }
        break;
    }
    case GPUD_DISPLAY_GET_STATS: gpud_display_statistics(&reply.stats.stats); size=sizeof(reply.stats); break;
    case GPUD_DISPLAY_MODE_GET: {
        struct gpud_display_output *o=&reply.setting.output;
        unsigned int index=r->data.mode.index,count=0; unsigned long long generation;
        int rc=index<GPUD_DISPLAY_MAX_OUTPUTS?gpud_display_outputs(index,o,&count,&generation):0;
        if (index>=count || (rc && rc!=-ENOSPC)) {
            memset(o,0,sizeof(*o)); error=index>=count?-ENOENT:rc; break;
        }
        if (o->mode_count>GPUD_DISPLAY_MAX_MODES) o->mode_count=GPUD_DISPLAY_MAX_MODES;
        memset(o->edid,0,sizeof(o->edid)); o->edid_length=0;
        struct gpud_settings settings;
        gpud_settings_get(&settings);
        gpud_settings_output_apply(o,&settings,-1);
        const struct gpud_display_mode_setting *saved=gpud_settings_output_mode(&settings,o->name);
        if (saved) reply.setting.saved=*saved;
        reply.setting.index=index; reply.setting.count=count; size=sizeof(reply.setting); break;
    }
    case GPUD_DISPLAY_MODE_SET: {
        const struct gpud_display_mode_request *m=&r->data.mode;
        struct gpud_display_output *o=&reply.setting.output;
        unsigned int count=0; unsigned long long generation;
        int connected=0;
        error=m->mode.width?-EINVAL:0;
        for (unsigned int i=0;i<GPUD_DISPLAY_MAX_OUTPUTS;i++) {
            int rc=gpud_display_outputs(i,o,&count,&generation);
            if (i>=count || (rc && rc!=-ENOSPC)) break;
            if (o->connection==1 && !strncmp(o->name,m->output,sizeof(o->name))) {
                connected=1;
                if (!m->mode.width || gpud_settings_mode_index(o,&m->mode)>=0) error=0;
                break;
            }
        }
        memset(o,0,sizeof(*o));
        if (!error && gpud_settings_set_display_mode(m->output,&m->mode)) error=-EIO;
        if (!error && connected) gpud_settings_note_change(m->output);
        char text[48];
        gpud_settings_mode_format(&m->mode,text,sizeof(text));
        fprintf(stderr,"pie-gpud: display mode output=%s request=%s pid=%u result=%d\n",m->output,text,audit->val[5],error);
        break;
    }
    case GPUD_DISPLAY_HUD_SET: case GPUD_DISPLAY_HUD_GET:
        error=gpud_hud_control(r->opcode==GPUD_DISPLAY_HUD_GET?GPUD_DISPLAY_HUD_QUERY:r->data.hud.enabled,&reply.hud.enabled,&reply.hud.visible);
        if (!error) size=sizeof(reply.hud);
        break;
    }
    b->result=wire_error(error);
respond:
    b->capabilities=gpud_display_capabilities();
    b->recovery=gpud_display_recovery_ready()?GPUD_DISPLAY_RECOVERY_CONSOLE:GPUD_DISPLAY_RECOVERY_NONE;
    if (failed) b->capabilities&=~GPUD_DISPLAY_CAP_AVAILABLE;
    b->body.msgh_descriptor_count=1; b->session.type=MACH_MSG_PORT_DESCRIPTOR;
    if (!b->session.disposition) b->session.disposition=MACH_MSG_TYPE_MOVE_SEND;
    if (owner(r,audit)) b->session_id=session;
    if (MACH_PORT_VALID(r->header.msgh_remote_port) && MACH_MSGH_BITS_REMOTE(r->header.msgh_bits)==MACH_MSG_TYPE_PORT_SEND_ONCE) {
        b->header=(mach_msg_header_t){.msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE,0)|MACH_MSGH_BITS_COMPLEX,
            .msgh_size=(mach_msg_size_t)size,.msgh_remote_port=r->header.msgh_remote_port,.msgh_id=GPUD_DISPLAY_REPLY_ID};
        r->header.msgh_remote_port=0;
        if (mach_msg(&b->header,MACH_SEND_MSG|MACH_SEND_TIMEOUT,(mach_msg_size_t)size,0,MACH_PORT_NULL,0,MACH_PORT_NULL)) {
            mach_msg_destroy(&b->header);
            if (acquired_session && session==acquired_session) take_back(GPUD_DISPLAY_CLIENT_DIED);
        }
    } else if (acquired_session && session==acquired_session) {
        mach_port_deallocate(mach_task_self(),session_port);
        take_back(GPUD_DISPLAY_CLIENT_DIED);
    }
}
int gpud_display_service_owns(void) { return session_port!=0; }
int gpud_display_service_start(void)
{
    authorized_pid=authorized_pidversion=0;
    kern_return_t error=bootstrap_check_in(bootstrap_port,GPUD_DISPLAY_SERVICE,&service_port);
    if (!error) error=mach_port_allocate(mach_task_self(),MACH_PORT_RIGHT_PORT_SET,&port_set);
    if (!error) error=gpud_loop_open(GPUD_LOOP_DISPLAY,port_set);
    if (!error) error=gpud_loop_source(GPUD_LOOP_DISPLAY,service_port,incoming_request,NULL);
    if (error) { gpud_display_service_stop(); return -EIO; }
    next_session=gpud_loop_now();
    gpud_display_schedule_epoch(next_session);
    gpud_bootfb_events_start();
    fprintf(stderr,"pie-gpud: display service checked in name=%s\n",GPUD_DISPLAY_SERVICE);
    return 0;
}
static int display_busy(void)
{
    if (failed) return 0;
    if (recovering || pending_hotplug || gpud_display_schedule_busy() || gpud_hud_pending()) return 1;
    for (unsigned int i=0;i<GPUD_DISPLAY_MAX_OUTPUTS;i++) if (clocks[i].armed) return 1;
    return 0;
}
int gpud_display_service_step(void)
{
    unsigned char incoming[sizeof(struct gpud_display_request)+sizeof(mach_msg_max_trailer_t)];
    gpud_loop_unbounded(GPUD_LOOP_DISPLAY,!display_busy());
    if (gpud_loop_step(GPUD_LOOP_DISPLAY,incoming,sizeof(incoming),gpud_display_deadline())) return -EIO;
    drain_deaths();
    for (unsigned int n=0;n<64 && !failed;n++) {
        struct gpud_display_update u; int rc=gpud_display_schedule_poll(&u);
        if (rc<0) {
            if (rc!=poll_logged) fprintf(stderr,"pie-gpud: display poll result=%d session=%llu\n",rc,(unsigned long long)session);
            poll_logged=rc;
            take_back(GPUD_DISPLAY_SERVER_STOPPING); return 0;
        }
        poll_logged=0;
        if (!rc) break;
        if (u.kind==GPUD_DISPLAY_VBLANK) {
            for (unsigned int i=0;i<GPUD_DISPLAY_MAX_OUTPUTS;i++) if (clocks[i].id==u.output_id) {
                clocks[i].sequence=u.sequence; clocks[i].timestamp=u.timestamp_ns;
                if (clocks[i].armed && u.sequence>=clocks[i].target) {
                    clocks[i].armed=0;
                    gpud_display_vblank_arm(clocks[i].id,0,0);
                    if (send_event(u.kind,0,0,&u)) { take_back(GPUD_DISPLAY_EVENT_OVERFLOW); break; }
                }
            }
        } else if (u.kind==GPUD_DISPLAY_HOTPLUG) {
            if (owner_port && u.generation>owner_generation && u.generation>pending_hotplug) pending_hotplug=u.generation;
        }
        else {
            if (u.result) u.kind=GPUD_DISPLAY_DISCARDED;
            if (send_event(u.kind,0,wire_error(u.result),&u)) take_back(GPUD_DISPLAY_EVENT_OVERFLOW);
        }
        if (n==63) gpud_loop_wake(GPUD_LOOP_DISPLAY,GPUD_WAKE_DISPLAY);
    }
    retry_recovery();
    if (!owner_port || pending_hotplug<=owner_generation) pending_hotplug=0;
    if (pending_hotplug && owner_port) {
        struct gpud_display_update update={.kind=GPUD_DISPLAY_HOTPLUG,.generation=pending_hotplug};
        if (!send_event(GPUD_DISPLAY_HOTPLUG,0,0,&update)) { owner_generation=pending_hotplug; pending_hotplug=0; }
        else take_back(GPUD_DISPLAY_EVENT_OVERFLOW);
    }
    return 0;
}
int gpud_display_service_stop(void)
{
    int owned=session_port!=0;
    int error=take_back(GPUD_DISPLAY_SERVER_STOPPING);
    if (!owned) error=restore_console();
    int recovery=retry_recovery();
    if (!error || error==-EBUSY) error=recovery;
    gpud_loop_close(GPUD_LOOP_DISPLAY);
    if (port_set) mach_port_mod_refs(mach_task_self(),port_set,MACH_PORT_RIGHT_PORT_SET,-1);
    if (service_port) mach_port_mod_refs(mach_task_self(),service_port,MACH_PORT_RIGHT_RECEIVE,-1);
    port_set=service_port=0;
    return error;
}
