/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include "gpud_platform_private.h"
#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_traps.h>
#include <pthread.h>
#include <servers/bootstrap.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gpud.h"
#include "gpud_access.h"
#include "gpud_darwin.h"
#include "gpud_gpu_backend.h"
#include "gpud_gpu_memory.h"
#include "gpud_gpu_account.h"
#include "gpud_driver_host.h"
#include "gpud_trace.h"
#include "gpud_timeline.h"
#include "gpud_loop.h"
#include "gpud_death.h"
#include "gpud_gpu_suspend.h"
#include "gpud_settings.h"
#define EVENT_RETRY_NS 1000000ULL
#define EVENT_RETRY_MAX_NS 64000000ULL
#define STOP_POLL_NS 10000000ULL
struct completion {
    unsigned long long job, cookie;
    int result;
};
struct client {
    audit_token_t audit;
    mach_port_t port, task;
    uint64_t serial;
    void *backend;
    struct gpud_gpu_account *account;
    int closing, dead, submitted;
    struct gpud_gpu_reply close_reply;
    struct completion backlog[GPUD_GPU_MAX_JOBS];
    unsigned int backlog_first, backlog_count;
    uint64_t retry_at, retry_ns;
};
struct waiter {
    struct client *client;
    void *object;
    uint64_t deadline;
    struct gpud_gpu_reply reply;
};
static struct client clients[GPUD_GPU_MAX_SESSIONS];
static struct waiter waiters[GPUD_GPU_MAX_SESSIONS*GPUD_GPU_MAX_WAITERS];
static mach_port_t service_port, port_set;
static pthread_t worker;
static int running, stopping, fatal, hardware_error, shutdown_error, backend_ready, initialized;
static uint64_t serial;
int gpud_gpu_service_stopping(void)
{
    return __atomic_load_n(&stopping,__ATOMIC_ACQUIRE) || __atomic_load_n(&fatal,__ATOMIC_ACQUIRE);
}
int gpud_gpu_requests_pending(void)
{
    const mach_port_t ports[] = {service_port};
    for (unsigned int i=0;i<sizeof(ports)/sizeof(ports[0]);i++) {
        if (!MACH_PORT_VALID(ports[i])) return 1;
        mach_port_status_t status={0};
        mach_msg_type_number_t count=MACH_PORT_RECEIVE_STATUS_COUNT;
        kern_return_t error=mach_port_get_attributes(mach_task_self(),ports[i],MACH_PORT_RECEIVE_STATUS,
            (mach_port_info_t)&status,&count);
        if (error || count!=MACH_PORT_RECEIVE_STATUS_COUNT) {
            fprintf(stderr,"pie-gpud: GPU queue query port=%u result=%#x expected=0 count=%u expected=%u\n",
                ports[i],error,count,MACH_PORT_RECEIVE_STATUS_COUNT);
            __atomic_store_n(&fatal,1,__ATOMIC_RELEASE);
            return 1;
        }
        if (status.mps_msgcount) return 1;
    }
    return gpud_loop_pending(GPUD_LOOP_GPU)!=0;
}
static uint64_t now_ns(void) { return gpud_loop_now(); }
static int zero(const void *data,size_t size)
{
    const unsigned char *p=data;
    for (size_t i=0;i<size;i++) if (p[i]) return 0;
    return 1;
}
static unsigned int wire_error(int error)
{
    static const unsigned short map[][2]={
        {EAGAIN,11},{ETIME,GPUD_GPU_TIME},{EOPNOTSUPP,GPUD_GPU_NOTSUP},{ENOTSUP,GPUD_GPU_NOTSUP},
        {ETIMEDOUT,GPUD_GPU_TIMEDOUT},{ECANCELED,GPUD_GPU_CANCELLED},
    };
    unsigned int value=error<0?(unsigned int)-error:(unsigned int)error;
    if (value<35 && value!=EDEADLK) return value;
    for (unsigned int i=0;i<sizeof(map)/sizeof(map[0]);i++) if (map[i][0]==value) return map[i][1];
    return GPUD_GPU_IO;
}
static void trace_request(const struct gpud_gpu_call *call,unsigned int pid)
{
    gpud_phase("gpu.request.begin",call->session,call->opcode);
    gpud_phase("gpu.request.origin",call->request_id,pid);
    if (call->opcode==GPUD_GPU_GET_PARAM)
        gpud_phase("gpu.request.param",call->args.param.param,call->args.param.pad);
    if (call->opcode==GPUD_GPU_PERFMON_SET_GLOBAL)
        gpud_phase("gpu.request.perfmon",call->args.perfmon_global.id,call->args.perfmon_global.flags);
}
static void respond(struct gpud_gpu_reply *reply)
{
    if (!MACH_PORT_VALID(reply->header.msgh_remote_port)) return;
    kern_return_t error=mach_msg(&reply->header,MACH_SEND_MSG|MACH_SEND_TIMEOUT,sizeof(*reply),0,MACH_PORT_NULL,0,MACH_PORT_NULL);
    if (error) mach_msg_destroy(&reply->header);
    reply->header.msgh_remote_port=MACH_PORT_NULL;
}
static void stats(struct gpud_gpu_stats *s)
{
    gpud_gpu_stats(s);
    unsigned long long buffers,imports,bytes;
    gpud_gpu_memory_counts(&buffers,&imports,&bytes);
    s->buffers=buffers; s->imports=imports; s->bytes=bytes;
    s->timeline_refs=gpud_timelines_refs();
    unsigned int state=0;
    unsigned int target=gpud_gpu_info()->target;
    int error=hardware_error?hardware_error:target==kPIEGfxTargetMali?gpud_platform_mali_power(3,&state):
        target==kPIEGfxTargetV3D?gpud_platform_v3d_power(3,&state):
        target==kPIEGfxTargetAdreno?gpud_platform_adreno_power(3,&state):-ENODEV;
    s->power_state=error?kPIEGfxUnknown:state;
    s->resets=gpud_gpu_reset_count();
    s->soc=gpud_device_info()->soc;
}
static void cancel_waits(struct client *c,int error)
{
    for (unsigned int i=0;i<sizeof(waiters)/sizeof(waiters[0]);i++) {
        struct waiter *w=&waiters[i];
        if (w->client!=c) continue;
        gpud_gpu_wait_end(w->object);
        w->reply.data.result=wire_error(gpud_gpu_device_error()?:error);
        respond(&w->reply);
        memset(w,0,sizeof(*w));
    }
}
static void closing(struct client *c,int dead)
{
    if (!c->closing) {
        gpud_phase("gpu.client.closing",c->serial,dead);
        fprintf(stderr,"pie-gpud: GPU retiring session=%llu pid=%u dead=%d\n",(unsigned long long)c->serial,c->audit.val[5],dead);
        c->closing=1;
        gpud_gpu_publish_outputs(c->backend);
        gpud_timelines_cancel_session(c->serial,-ECANCELED);
        gpud_gpu_cancel(c->backend);
        cancel_waits(c,dead?-EIO:-ECANCELED);
    }
    c->dead|=dead;
}
static void release_client(struct client *c)
{
    gpud_phase("gpu.client.close.begin",c->serial,c->dead);
    int error=gpud_gpu_close(c->backend);
    gpud_gpu_account_release(c->account);
    gpud_phase("gpu.client.close.end",c->serial,error);
    if (error) {
        fprintf(stderr,"pie-gpud: GPU close session=%llu result=%d expected=0\n",(unsigned long long)c->serial,error);
        hardware_error=error;
    }
    c->close_reply.data.result=wire_error(error);
    respond(&c->close_reply);
    gpud_death_unwatch(c->port,GPUD_DEATH_DEAD_NAME,GPUD_LOOP_GPU);
    mach_port_deallocate(mach_task_self(),c->port);
    if (c->task) {
        gpud_death_unwatch(c->task,GPUD_DEATH_DEAD_NAME,GPUD_LOOP_GPU);
        mach_port_deallocate(mach_task_self(),c->task);
    }
    memset(c,0,sizeof(*c));
}
static void client_died(unsigned int port)
{
    for (unsigned int i=0;i<GPUD_GPU_MAX_SESSIONS;i++)
        if (clients[i].backend && (clients[i].port==port || (clients[i].task && clients[i].task==port))) closing(&clients[i],1);
}
static int own_port(mach_port_t port)
{
    mach_port_type_t type=0;
    return port==service_port || mach_port_type(mach_task_self(),port,&type) || (type&MACH_PORT_TYPE_RECEIVE);
}
static mach_port_t watch_process(const audit_token_t *audit,uint64_t session)
{
    mach_port_t task=MACH_PORT_NULL;
    audit_token_t current={0};
    mach_msg_type_number_t count=TASK_AUDIT_TOKEN_COUNT;
    kern_return_t error=task_name_for_pid(mach_task_self(),(int)audit->val[5],&task);
    if (!error) error=task_info(task,TASK_AUDIT_TOKEN,(task_info_t)&current,&count);
    if (!error && memcmp(&current,audit,sizeof(current))) error=KERN_INVALID_NAME;
    if (!error && gpud_death_watch(task,GPUD_DEATH_DEAD_NAME,GPUD_LOOP_GPU)) error=KERN_RESOURCE_SHORTAGE;
    if (!error) return task;
    if (MACH_PORT_VALID(task)) mach_port_deallocate(mach_task_self(),task);
    fprintf(stderr,"pie-gpud: GPU session=%llu pid=%u process watch result=%#x; session follows its event port only\n",
        (unsigned long long)session,audit->val[5],error);
    return MACH_PORT_NULL;
}
static void audit_clients(uint64_t now)
{
    (void)now;
    unsigned int port, kind;
    while (gpud_death_take(GPUD_LOOP_GPU, &port, &kind))
        if (kind == GPUD_DEATH_DEAD_NAME) client_died(port);
}
static int deliver(struct client *c,const struct completion *done)
{
    struct gpud_gpu_event event={.header={.msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,0),
        .msgh_size=sizeof(event),.msgh_remote_port=c->port,.msgh_id=GPUD_GPU_EVENT_ID},
        .version=GPUD_GPU_VERSION,.kind=GPUD_GPU_COMPLETE,.result=wire_error(done->result),.session=c->serial,.job=done->job,.cookie=done->cookie};
    kern_return_t error=mach_msg(&event.header,MACH_SEND_MSG|MACH_SEND_TIMEOUT,sizeof(event),0,MACH_PORT_NULL,0,MACH_PORT_NULL);
    if (!error) return 0;
    if (error==MACH_SEND_TIMED_OUT) { mach_msg_destroy(&event.header); return 1; }
    fprintf(stderr,"pie-gpud: GPU completion delivery session=%llu job=%llu result=%#x expected=0; retiring\n",(unsigned long long)c->serial,done->job,error);
    closing(c,1);
    return -1;
}
static void deliver_backlog(struct client *c,uint64_t now)
{
    if (c->backlog_count && !c->dead && now<c->retry_at) return;
    while (c->backlog_count && !c->dead) {
        int sent=deliver(c,&c->backlog[c->backlog_first]);
        if (sent>0) {
            if (!c->retry_ns)
                fprintf(stderr,"pie-gpud: GPU completion queue full session=%llu held=%u; retrying from %llu ms to %llu ms\n",
                    (unsigned long long)c->serial,c->backlog_count,EVENT_RETRY_NS/1000000ULL,EVENT_RETRY_MAX_NS/1000000ULL);
            c->retry_ns=c->retry_ns?c->retry_ns*2:EVENT_RETRY_NS;
            if (c->retry_ns>EVENT_RETRY_MAX_NS) c->retry_ns=EVENT_RETRY_MAX_NS;
            c->retry_at=now+c->retry_ns; return;
        }
        c->backlog_first=(c->backlog_first+1)%GPUD_GPU_MAX_JOBS; c->backlog_count--;
    }
    if (c->dead) c->backlog_count=0;
    c->retry_ns=c->retry_at=0;
}
static uint64_t delivery_deadline(void)
{
    uint64_t deadline=~0ULL;
    for (unsigned int i=0;i<GPUD_GPU_MAX_SESSIONS;i++)
        if (clients[i].backend && clients[i].backlog_count && clients[i].retry_at<deadline) deadline=clients[i].retry_at;
    return deadline;
}
static void poll_clients(void)
{
    int fault=gpud_gpu_device_error()?:gpud_device_error(GPUD_DEVICE_GPU);
    if (fault) hardware_error=fault;
    else if (!hardware_error && gpud_gpu_info()->target==kPIEGfxTargetAdreno && !gpud_target_available(kPIEGfxTargetAdreno))
        hardware_error=-ENODEV;
    gpud_timelines_poll();
    for (unsigned int i=0;i<GPUD_GPU_MAX_SESSIONS;i++) {
        struct client *c=&clients[i];
        if (!c->backend) continue;
        if (fault) cancel_waits(c,fault);
        gpud_gpu_check_inputs(c->backend);
        struct completion done;
        while ((c->dead || c->closing || c->backlog_count<GPUD_GPU_MAX_JOBS) && gpud_gpu_poll(c->backend,&done.job,&done.cookie,&done.result)) {
            if (c->dead || c->backlog_count>=GPUD_GPU_MAX_JOBS) continue;
            c->backlog[(c->backlog_first+c->backlog_count)%GPUD_GPU_MAX_JOBS]=done; c->backlog_count++;
        }
        if (!c->dead && !c->closing && c->backlog_count>=GPUD_GPU_MAX_JOBS) gpud_gpu_publish_outputs(c->backend);
        deliver_backlog(c,now_ns());
        if (c->closing && gpud_gpu_idle(c->backend)) release_client(c);
    }
    uint64_t now=now_ns();
    for (unsigned int i=0;i<sizeof(waiters)/sizeof(waiters[0]);i++) {
        struct waiter *w=&waiters[i];
        if (!w->object) continue;
        int ready=gpud_gpu_wait_ready(w->object);
        if (!ready && now<w->deadline) continue;
        w->reply.data.result=ready<0?wire_error(ready):ready?0:GPUD_GPU_TIME;
        w->reply.data.args.wait.timeout_ns=w->deadline>now?w->deadline-now:0;
        gpud_gpu_wait_end(w->object);
        respond(&w->reply);
        memset(w,0,sizeof(*w));
    }
}
static unsigned long long opcode_count[GPUD_GPU_SET_MEMORY+2],opcode_ns[GPUD_GPU_SET_MEMORY+2];
static int opcode_stats;
static void opcode_record(unsigned int opcode,unsigned long long ns)
{
    unsigned int bucket=opcode>=GPUD_GPU_HELLO && opcode<=GPUD_GPU_SET_MEMORY?opcode:GPUD_GPU_SET_MEMORY+1;
    __atomic_add_fetch(&opcode_count[bucket],1,__ATOMIC_RELAXED);
    __atomic_add_fetch(&opcode_ns[bucket],ns,__ATOMIC_RELAXED);
}
static void opcode_report(unsigned long long elapsed)
{
    for (unsigned int i=0;i<GPUD_GPU_SET_MEMORY+2;i++) {
        unsigned long long count=__atomic_exchange_n(&opcode_count[i],0,__ATOMIC_RELAXED);
        unsigned long long ns=__atomic_exchange_n(&opcode_ns[i],0,__ATOMIC_RELAXED);
        if (count) fprintf(stderr,"pie-gpud: opcode=%u requests_hz=%.2f handler_wall_us_each=%.1f\n",i,count*1e9/elapsed,ns/1e3/count);
    }
}
static int clock_get(struct gpud_gpu_clock *clock)
{
    if (hardware_error) return hardware_error;
    if (!backend_ready) return -ENODEV;
    struct gpud_driver_clock driver;
    int error=gpud_gpu_clock_get(&driver);
    if (error) return error;
    struct gpud_settings settings;
    gpud_settings_get(&settings);
    *clock=(struct gpud_gpu_clock){.rate_hz=driver.rate_hz,.minimum_hz=driver.minimum_hz,.maximum_hz=driver.maximum_hz,
        .saved_hz=settings.gpu_clock_hz,.preset_count=driver.count};
    memcpy(clock->presets,driver.presets,driver.count*sizeof(clock->presets[0]));
    return 0;
}
static int clock_set(unsigned long long hz,unsigned int pid)
{
    struct gpud_gpu_clock clock;
    int error=clock_get(&clock);
    if (error) return error;
    int preset=!hz;
    for (unsigned int i=0;i<clock.preset_count;i++) if (clock.presets[i]==hz) preset=1;
    if (!preset) return -EINVAL;
    for (unsigned int i=0;i<GPUD_GPU_MAX_SESSIONS;i++) if (clients[i].backend && !gpud_gpu_idle(clients[i].backend)) return -EBUSY;
    error=gpud_settings_set_gpu_clock(hz);
    if (!error) {
        error=gpud_gpu_clock_set(hz);
        if (error && gpud_settings_set_gpu_clock(clock.saved_hz)) {
            fprintf(stderr,"pie-gpud: GPU clock setting rollback failed pid=%u\n",pid);
            error=-EIO;
        }
    } else error=-EIO;
    fprintf(stderr,"pie-gpud: GPU clock request=%llu pid=%u result=%d\n",hz,pid,error);
    return error;
}
void gpud_gpu_clock_rejected(unsigned long long requested,unsigned long long accepted,int error)
{
    fprintf(stderr,"pie-gpud: GPU clock request=%llu rejected on resume result=%d; using %llu\n",requested,error,accepted);
    int saved=gpud_settings_set_gpu_clock(accepted);
    if (saved) fprintf(stderr,"pie-gpud: GPU clock setting rollback result=%d\n",saved);
}
static int memory_get(struct gpud_gpu_memory_state *memory)
{
    if (hardware_error) return hardware_error;
    if (!backend_ready) return -ENODEV;
    gpud_gpu_account_memory(memory);
    return 0;
}
static int memory_update(const struct gpud_gpu_memory_set *set,unsigned long long previous,unsigned int *reason)
{
    struct gpud_settings next;
    gpud_settings_get(&next);
    unsigned long long saved=next.gpu_memory[set->item];
    next.gpu_memory[set->item]=set->bytes;
    unsigned long long total=gpud_gpu_account_planned(next.gpu_memory);
    if (total<previous) gpud_gpu_account_configure(next.gpu_memory);
    if (gpud_gpu_limit_set(total)) *reason=GPUD_GPU_MEMORY_DRIVER_REFUSED;
    else if (!gpud_settings_set_gpu_memory(set->item,set->bytes)) {
        if (total>=previous) gpud_gpu_account_configure(next.gpu_memory);
        return 0;
    }
    if (gpud_gpu_limit_set(previous)) fprintf(stderr,"pie-gpud: GPU memory rollback to %llu failed\n",previous);
    if (total<previous) {
        next.gpu_memory[set->item]=saved;
        gpud_gpu_account_configure(next.gpu_memory);
    }
    return -EIO;
}
static int memory_set(const struct gpud_gpu_memory_set *set,unsigned int pid,union gpud_gpu_args *reply)
{
    struct gpud_gpu_memory_state memory;
    int error=memory_get(&memory);
    if (error) return error;
    unsigned long long limit=0;
    unsigned int reason=gpud_gpu_account_check(set->item,set->bytes,&limit);
    error=reason?-EINVAL:memory_update(set,memory.values[GPUD_GPU_MEMORY_TOTAL].active_bytes,&reason);
    if (reason)
        reply->memory_set=(struct gpud_gpu_memory_set){.item=set->item,.reason=reason,.bytes=set->bytes,.limit_bytes=limit};
    if (!error) gpud_gpu_account_memory(&reply->memory);
    fprintf(stderr,"pie-gpud: GPU memory request item=%u bytes=%llu pid=%u reason=%u result=%d\n",
        set->item,(unsigned long long)set->bytes,pid,reason,error);
    return error;
}
static void dispatch(struct gpud_gpu_request *request,const audit_token_t *audit)
{
    struct gpud_gpu_reply reply={.header={.msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE,0),
        .msgh_size=sizeof(reply),.msgh_id=GPUD_GPU_REPLY_ID},.version=GPUD_GPU_VERSION};
    int can_reply=MACH_MSGH_BITS_REMOTE(request->header.msgh_bits)==MACH_MSG_TYPE_PORT_SEND_ONCE;
    if (can_reply) { reply.header.msgh_remote_port=request->header.msgh_remote_port; request->header.msgh_remote_port=MACH_PORT_NULL; }
    if (request->header.msgh_size==sizeof(*request)) {
        reply.opcode=request->call.opcode; reply.data.request_id=request->call.request_id; reply.data.cookie=request->call.cookie;
    }
    const struct gpud_driver_gpu_info *info=gpud_gpu_info();
    reply.data.capabilities=GPUD_GPU_CAP_TIMELINES|GPUD_GPU_CAP_MEMORY_LIMITS|info->family;
    if (!hardware_error) reply.data.capabilities|=GPUD_GPU_CAP_AVAILABLE|info->capabilities;
    reply.data.server_version=GPUD_GPU_VERSION;
    reply.data.result=gpud_gpu_validate(request);
    if (!reply.data.result && audit && !zero(audit,sizeof(*audit)) &&
        (request->call.opcode==GPUD_GPU_SET_CLOCK || request->call.opcode==GPUD_GPU_SET_MEMORY) && audit->val[1])
        reply.data.result=GPUD_GPU_PERM;
    if (!reply.data.result && (!audit || zero(audit,sizeof(*audit)) ||
        (request->call.opcode!=GPUD_GPU_GET_CLOCK && request->call.opcode!=GPUD_GPU_GET_MEMORY && !gpud_video_authorized(audit))))
        reply.data.result=GPUD_GPU_ACCESS;
    if (reply.data.result) { respond(&reply); return; }
    if (__atomic_load_n(&fatal,__ATOMIC_ACQUIRE) || __atomic_load_n(&stopping,__ATOMIC_ACQUIRE)) {
        reply.data.result=GPUD_GPU_IO; respond(&reply); return;
    }
    struct gpud_gpu_call *call=&request->call;
    trace_request(call,audit->val[5]);
    struct client *c=NULL,*free_client=NULL;
    for (unsigned int i=0;i<GPUD_GPU_MAX_SESSIONS;i++) {
        if (!clients[i].backend) { free_client=&clients[i]; continue; }
        if (!memcmp(&clients[i].audit,audit,sizeof(*audit))) c=&clients[i];
    }
    int error=0;
    if (call->opcode==GPUD_GPU_HELLO) error=0;
    else if (call->opcode==GPUD_GPU_GET_BACKEND) reply.data.args.backend=info->backend;
    else if (call->opcode==GPUD_GPU_GET_MEMORY_LIMITS) {
        gpud_gpu_class_limits(c?c->account:NULL,(unsigned int)call->args.values[0],&reply.data.args.memory_limits);
    }
    else if (call->opcode==GPUD_GPU_GET_CLOCK) error=clock_get(&reply.data.args.clock);
    else if (call->opcode==GPUD_GPU_SET_CLOCK) error=audit->val[1]?-EPERM:clock_set(call->args.clock.saved_hz,audit->val[5]);
    else if (call->opcode==GPUD_GPU_GET_MEMORY) error=memory_get(&reply.data.args.memory);
    else if (call->opcode==GPUD_GPU_SET_MEMORY) error=audit->val[1]?-EPERM:memory_set(&call->args.memory_set,audit->val[5],&reply.data.args);
    else if (call->opcode==GPUD_GPU_STATS) {
        stats(&reply.data.stats);
        if (hardware_error) reply.data.capabilities=GPUD_GPU_CAP_TIMELINES|GPUD_GPU_CAP_MEMORY_LIMITS|
            info->family;
    }
    else if (call->opcode==GPUD_GPU_OPEN) {
        if (hardware_error) error=hardware_error;
        else if (call->session) error=-22;
        else if (c) error=-16;
        else if (!free_client) error=-28;
        else {
            c=free_client;
            kern_return_t result=own_port(request->ports[0].name)?KERN_INVALID_RIGHT:
                mach_port_mod_refs(mach_task_self(),request->ports[0].name,MACH_PORT_RIGHT_SEND,1);
            if (result) error=-22;
            else {
                result=gpud_death_watch(request->ports[0].name,GPUD_DEATH_DEAD_NAME,GPUD_LOOP_GPU);
                if (result) error=-22;
                else {
                    c->account=gpud_gpu_account_create((unsigned int)call->args.values[0]);
                    error=c->account?gpud_gpu_open((unsigned int)call->args.values[0],c->account,&c->backend):-12;
                    if (error) { gpud_gpu_account_release(c->account); c->account=NULL; c->backend=NULL; }
                }
                if (error) {
                    hardware_error=gpud_gpu_device_error()?:gpud_gpu_retirement_error();
                    if (hardware_error) reply.data.capabilities=GPUD_GPU_CAP_TIMELINES|GPUD_GPU_CAP_MEMORY_LIMITS|
                        info->family;
                    gpud_death_unwatch(request->ports[0].name,GPUD_DEATH_DEAD_NAME,GPUD_LOOP_GPU);
                    mach_port_deallocate(mach_task_self(),request->ports[0].name);
                } else {
                    c->port=request->ports[0].name; c->audit=*audit; c->serial=++serial;
                    if (!c->serial) c->serial=++serial;
                    c->task=watch_process(audit,c->serial);
                    reply.data.session=c->serial;
                    gpud_phase("gpu.client.opened",c->serial,audit->val[5]);
                    fprintf(stderr,"pie-gpud: GPU opened session=%llu pid=%u\n",(unsigned long long)c->serial,audit->val[5]);
                }
            }
        }
    } else if (!c || c->serial!=call->session || c->port!=request->ports[0].name) error=-13;
    else if (c->closing) error=-16;
    else {
        reply.data.session=c->serial;
        if (call->opcode==GPUD_GPU_CLOSE) {
            c->close_reply=reply; reply.header.msgh_remote_port=MACH_PORT_NULL; closing(c,0);
        } else if (call->opcode==GPUD_GPU_WAIT_BO) {
            struct waiter *w=NULL;
            unsigned int count=0;
            for (unsigned int i=0;i<sizeof(waiters)/sizeof(waiters[0]);i++) {
                if (waiters[i].client==c && waiters[i].object) count++;
                if (!w && !waiters[i].object) w=&waiters[i];
            }
            if (!w || count>=GPUD_GPU_MAX_WAITERS) error=-28;
            else {
                error=gpud_gpu_wait_begin(c->backend,call->args.wait.handle,&w->object);
                if (!error) {
                    w->client=c; w->reply=reply; w->reply.data.args.wait=call->args.wait;
                    uint64_t now=now_ns(); w->deadline=UINT64_MAX-now<call->args.wait.timeout_ns?UINT64_MAX:now+call->args.wait.timeout_ns;
                    reply.header.msgh_remote_port=MACH_PORT_NULL;
                }
            }
        } else {
            if (!c->submitted && call->opcode>=GPUD_GPU_SUBMIT_CL && call->opcode<=GPUD_GPU_SUBMIT_CPU) {
                fprintf(stderr,"pie-gpud: GPU first submit session=%llu pid=%u opcode=%u BOs=%u\n",(unsigned long long)c->serial,c->audit.val[5],call->opcode,call->bo_count);
                c->submitted=1;
            }
            unsigned int ports[2*GPUD_GPU_MAX_FENCES];
            for (unsigned int i=0;i<2*GPUD_GPU_MAX_FENCES;i++) ports[i]=request->ports[GPUD_GPU_IN_PORT+i].name;
            struct gpud_gpu_surface_ref surface={0};
            if (call->opcode==GPUD_GPU_IMPORT_SURFACE) {
                surface.port=request->ports[1].name;
                gpud_gpu_surface_info(&surface);
            }
            unsigned int refused=call->opcode>=GPUD_GPU_DRIVER_FIRST?gpud_gpu_private_check(call):0;
            if (refused) { reply.data.result=refused; respond(&reply); return; }
            error=gpud_gpu_call(c->backend,call,call->opcode==GPUD_GPU_IMPORT_SURFACE?&surface:NULL,ports,&reply.data);
        }
    }
    if (error==-ENOSPC) {
        struct gpud_gpu_memory_limits limits={0};
        gpud_gpu_class_limits(c && c->port?c->account:NULL,0,&limits);
        fprintf(stderr,"pie-gpud: GPU ENOSPC opcode=%u session=%llu session_bytes=%llu/%llu virtual_bytes=%llu/%llu shared_bytes=%llu/%llu shared_objects=%u/%u max_bos=%u max_jobs=%u max_sessions=%u\n",
            call->opcode,(unsigned long long)call->session,(unsigned long long)limits.session_used_bytes,(unsigned long long)limits.session_bytes,
            (unsigned long long)limits.session_reserved_bytes,(unsigned long long)limits.session_virtual_bytes,
            (unsigned long long)limits.device_used_bytes,(unsigned long long)limits.shared_connection_bytes,
            limits.live_objects,limits.max_shared_objects,limits.max_bos,limits.max_jobs,limits.max_sessions);
    }
    reply.data.result=wire_error(error);
    respond(&reply);
}
static void incoming_request(void *context, void *message, const void *audit)
{
    (void)context;
    struct gpud_gpu_request *request = message;
    unsigned int opcode=request->header.msgh_size==sizeof(*request)?request->call.opcode:0;
    gpud_loop_request(GPUD_LOOP_GPU,opcode);
    unsigned long long started=opcode_stats?gpud_loop_now():0;
    dispatch(request,audit);
    if (opcode_stats) opcode_record(opcode,gpud_loop_now()-started);
}
static unsigned long long maintenance_at=~0ULL;
static void maintenance(void *context, unsigned long long now);
static void maintenance_arm(unsigned long long now)
{
    unsigned long long due=!backend_ready || gpud_gpu_device_error()?~0ULL:gpud_gpu_maintenance_due(now);
    unsigned long long at=gpud_loop_rearm(maintenance_at,due,now,GPUD_GPU_MAINTENANCE_SPACING_NS);
    if (at!=maintenance_at && !gpud_loop_timer_set(GPUD_LOOP_GPU,0,at,maintenance,NULL)) maintenance_at=at;
}
static void maintenance(void *context, unsigned long long now)
{
    (void)context;
    maintenance_at=~0ULL;
    if (backend_ready && !gpud_gpu_device_error() && !__atomic_load_n(&stopping,__ATOMIC_ACQUIRE)) {
        int error=gpud_gpu_collect();
        if (error) hardware_error=error;
    }
    maintenance_arm(now);
}
static unsigned long long add_ns(unsigned long long time,unsigned long long span)
{
    return time>~0ULL-span?~0ULL:time+span;
}
static void restore_clock(void)
{
    struct gpud_settings settings;
    gpud_settings_get(&settings);
    if (!settings.gpu_clock_hz) return;
    int error=gpud_gpu_clock_set(settings.gpu_clock_hz);
    fprintf(stderr,"pie-gpud: GPU clock saved=%llu result=%d%s\n",settings.gpu_clock_hz,error,error?"; using auto":"");
}
static void *serve(void *unused)
{
    (void)unused;
    if (!hardware_error) {
        unsigned long long began=now_ns();
        hardware_error=gpud_gpu_initialize();
        if (hardware_error) fprintf(stderr,"pie-gpud: GPU backend initialization result=%d expected=0; display service remains enabled\n",hardware_error);
        else { backend_ready=1; fprintf(stderr,"pie-gpud: GPU backend initialized elapsed_ns=%llu\n",now_ns()-began); restore_clock(); }
    }
    __atomic_store_n(&initialized,1,__ATOMIC_RELEASE);
    gpud_loop_stats(GPUD_LOOP_GPU,0);
    opcode_stats=gpud_stats_enabled() && !gpud_stats_register(opcode_report);
    maintenance_at=gpud_loop_now();
    if (gpud_loop_timer_set(GPUD_LOOP_GPU,0,maintenance_at,maintenance,NULL)) maintenance_at=~0ULL;
    for (;;) {
        int stop=gpud_gpu_service_stopping();
        if (stop) for (unsigned int i=0;i<GPUD_GPU_MAX_SESSIONS;i++) if (clients[i].backend) closing(&clients[i],1);
        audit_clients(now_ns());
        poll_clients();
        if (gpud_gpu_suspend_pending()) gpud_gpu_suspend_run();
        unsigned int active=0;
        for (unsigned int i=0;i<GPUD_GPU_MAX_SESSIONS;i++) if (clients[i].backend) active++;
        if (stop && !active) break;
        union {
            struct gpud_gpu_request request;
            unsigned char bytes[sizeof(struct gpud_gpu_request)+sizeof(mach_msg_max_trailer_t)];
        } incoming;
        uint64_t deadline=delivery_deadline(),input_due=backend_ready?gpud_gpu_input_due():~0ULL;
        if (input_due<deadline) deadline=input_due;
        for (unsigned int i=0;i<sizeof(waiters)/sizeof(waiters[0]);i++)
            if (waiters[i].object && waiters[i].deadline<deadline) deadline=waiters[i].deadline;
        maintenance_arm(gpud_loop_now());
        if (stop) {
            unsigned long long poll=add_ns(gpud_loop_now(),STOP_POLL_NS);
            if (poll<deadline) deadline=poll;
        }
        gpud_loop_unbounded(GPUD_LOOP_GPU,!stop && (hardware_error || gpud_gpu_quiet()));
        if (gpud_loop_step(GPUD_LOOP_GPU,&incoming,sizeof(incoming),deadline))
            __atomic_store_n(&fatal,1,__ATOMIC_RELEASE);
    }
    shutdown_error=gpud_gpu_shutdown();
    if (shutdown_error)
        fprintf(stderr,"pie-gpud: GPU shutdown result=%d expected=0\n",shutdown_error);
    gpud_driver_thread_exit();
    gpud_loop_wake(GPUD_LOOP_DISPLAY,GPUD_WAKE_GPU);
    return NULL;
}
int gpud_gpu_service_status(void) { return __atomic_load_n(&fatal,__ATOMIC_ACQUIRE)?-EIO:0; }
int gpud_gpu_service_initialized(void) { return __atomic_load_n(&initialized,__ATOMIC_ACQUIRE); }
int gpud_gpu_service_start(int enabled)
{
    shutdown_error=backend_ready=0;
    __atomic_store_n(&initialized,0,__ATOMIC_RELEASE);
    unsigned int required=gpud_gpu_info()->target;
    hardware_error=enabled && gpud_gpu_available() && gpud_target_available(required)?0:-19;
    kern_return_t error=bootstrap_check_in(bootstrap_port,GPUD_GPU_SERVICE,&service_port);
    if (error) {
        fprintf(stderr,"pie-gpud: GPU bootstrap check-in name=%s result=%#x expected=0; refusing to run\n",GPUD_GPU_SERVICE,error);
        service_port=MACH_PORT_NULL; return -EIO;
    }
    error=mach_port_allocate(mach_task_self(),MACH_PORT_RIGHT_PORT_SET,&port_set);
    if (!error) error=mach_port_move_member(mach_task_self(),service_port,port_set);
    if (!error) error=gpud_loop_open(GPUD_LOOP_GPU,port_set)?KERN_FAILURE:0;
    if (!error) error=gpud_loop_source(GPUD_LOOP_GPU,service_port,incoming_request,NULL)?KERN_FAILURE:0;
    if (hardware_error) fprintf(stderr,"pie-gpud: GPU backend unavailable result=%d expected=0 enabled=%d target_count=%u required=%u; display service remains enabled\n",
        hardware_error,enabled,gpud_device_info()->targetCount,required);
    int available=!hardware_error;
    if (!error) error=pthread_create(&worker,NULL,serve,NULL)?KERN_FAILURE:0;
    if (error) {
        fprintf(stderr,"pie-gpud: GPU service setup result=%#x expected=0\n",error);
        gpud_gpu_service_stop(); return -EIO;
    }
    running=1;
    fprintf(stderr,"pie-gpud: GPU service checked in name=%s target_available=%d access=root-or-video max_sessions=%u\n",GPUD_GPU_SERVICE,available,GPUD_GPU_MAX_SESSIONS);
    return 0;
}
int gpud_gpu_service_stop(void)
{
    gpud_phase("gpu.service.stop.begin",running,0);
    if (running) {
        __atomic_store_n(&stopping,1,__ATOMIC_RELEASE);
        gpud_loop_wake(GPUD_LOOP_GPU,GPUD_WAKE_MESSAGE);
        pthread_join(worker,NULL); running=0;
    }
    gpud_loop_close(GPUD_LOOP_GPU);
    gpud_phase("gpu.service.stop.end",running,hardware_error);
    if (port_set) mach_port_mod_refs(mach_task_self(),port_set,MACH_PORT_RIGHT_PORT_SET,-1);
    if (service_port) mach_port_mod_refs(mach_task_self(),service_port,MACH_PORT_RIGHT_RECEIVE,-1);
    port_set=service_port=MACH_PORT_NULL;
    return gpud_gpu_service_status() ?: shutdown_error;
}
