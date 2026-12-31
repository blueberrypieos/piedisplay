/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */

#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>
#include <IOSurface/IOSurfaceTimeline.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <poll.h>
#include <servers/bootstrap.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "pie/gpud_gpu.h"
struct bo {
    uint32_t handle,size,offset;
    uint8_t *map;
    IOSurfaceRef surface;
    mach_port_t port;
    bool locked;
};
#include "gpu_jobs.h"
#include "panfrost_jobs.h"
#include "fence_ipc.h"
#include "pie/gpud_client_death.h"
static unsigned long long allocation_limit;
static unsigned int backend_driver;
static struct gpud_gpu_stats baseline;
static bool backend_info(void);

static mach_port_t server_port,event_port,reply_port;
static uint64_t session,request_id,cookie;
static unsigned int failures,checks;
static int revision;
static bool transport_ok=true;
static int stay_powered=-1;
extern char **environ;
static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC,&t);
    return (uint64_t)t.tv_sec*1000000000+t.tv_nsec;
}
static bool check(const char *name,bool success,const char *format,...) __attribute__((format(printf,3,4)));
static bool check(const char *name,bool success,const char *format,...)
{
    checks++;
    if (success) return true;
    failures++;
    fprintf(stderr,"gputest: FAIL %s: ",name);
    va_list args;
    va_start(args,format); vfprintf(stderr,format,args); va_end(args);
    fputc('\n',stderr);
    return false;
}
static bool connect_service(void)
{
    kern_return_t error=bootstrap_look_up(bootstrap_port,GPUD_GPU_SERVICE,&server_port);
    if (!error) error=mach_port_allocate(mach_task_self(),MACH_PORT_RIGHT_RECEIVE,&reply_port);
    if (!error) error=mach_port_allocate(mach_task_self(),MACH_PORT_RIGHT_RECEIVE,&event_port);
    if (!error) error=mach_port_insert_right(mach_task_self(),event_port,event_port,MACH_MSG_TYPE_MAKE_SEND);
    mach_port_limits_t limits={.mpl_qlimit=GPUD_GPU_MAX_JOBS};
    if (!error) error=mach_port_set_attributes(mach_task_self(),event_port,MACH_PORT_LIMITS_INFO,(mach_port_info_t)&limits,MACH_PORT_LIMITS_INFO_COUNT);
    if (!error) error=client_watch_dead(server_port,event_port);
    return check("connect",!error,"name=%s result=%#x expected=0 server=%u reply=%u event=%u expected valid",GPUD_GPU_SERVICE,error,server_port,reply_port,event_port);
}
static bool rpc_exchange(struct gpud_gpu_call *call,mach_port_t surface,const mach_port_t *inputs,const mach_port_t *outputs,struct gpud_gpu_result_data *out)
{
    if (!transport_ok) return false;
    struct gpud_gpu_request request={.header={.msgh_bits=MACH_MSGH_BITS_COMPLEX|MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,MACH_MSG_TYPE_MAKE_SEND_ONCE),
        .msgh_size=sizeof(request),.msgh_remote_port=server_port,.msgh_local_port=reply_port,.msgh_id=GPUD_GPU_REQUEST_ID},
        .body={.msgh_descriptor_count=GPUD_GPU_PORTS},.version=GPUD_GPU_VERSION,.call=*call};
    request.call.request_id=++request_id;
    bool global=call->opcode==GPUD_GPU_HELLO || call->opcode==GPUD_GPU_STATS || call->opcode==GPUD_GPU_GET_BACKEND || call->opcode==GPUD_GPU_GET_MEMORY_LIMITS;
    request.call.session=global || call->opcode==GPUD_GPU_OPEN?0:session;
    for (unsigned int i=0;i<GPUD_GPU_PORTS;i++) request.ports[i]=(mach_msg_port_descriptor_t){.disposition=MACH_MSG_TYPE_COPY_SEND,.type=MACH_MSG_PORT_DESCRIPTOR};
    request.ports[0]=(mach_msg_port_descriptor_t){.name=global?MACH_PORT_NULL:event_port,.disposition=MACH_MSG_TYPE_COPY_SEND,.type=MACH_MSG_PORT_DESCRIPTOR};
    request.ports[1]=(mach_msg_port_descriptor_t){.name=surface,.disposition=MACH_MSG_TYPE_COPY_SEND,.type=MACH_MSG_PORT_DESCRIPTOR};
    for (unsigned int i=0;i<call->in_fence_count && i<GPUD_GPU_MAX_FENCES;i++) request.ports[GPUD_GPU_IN_PORT+i].name=inputs?inputs[i]:MACH_PORT_NULL;
    for (unsigned int i=0;i<call->out_fence_count && i<GPUD_GPU_MAX_FENCES;i++) request.ports[GPUD_GPU_OUT_PORT+i].name=outputs?outputs[i]:MACH_PORT_NULL;
    union {
        struct gpud_gpu_request request;
        struct gpud_gpu_reply reply;
        unsigned char bytes[sizeof(request)+sizeof(mach_msg_max_trailer_t)];
    } message;
    memset(&message,0,sizeof(message)); message.request=request;
    kern_return_t error=mach_msg(&message.request.header,MACH_SEND_MSG|MACH_SEND_TIMEOUT|MACH_RCV_MSG|MACH_RCV_TIMEOUT,
        sizeof(request),sizeof(message),reply_port,20000,MACH_PORT_NULL);
    if (!check("Mach RPC",!error,"opcode=%u request=%llu result=%#x expected=0",call->opcode,(unsigned long long)request_id,error)) {
        transport_ok=false; return false;
    }
    struct gpud_gpu_reply *r=&message.reply;
    bool layout=!(r->header.msgh_bits&MACH_MSGH_BITS_COMPLEX) && r->header.msgh_id==GPUD_GPU_REPLY_ID &&
        r->header.msgh_size==sizeof(*r) && r->version==GPUD_GPU_VERSION && r->opcode==call->opcode && r->data.request_id==request_id;
    if (!check("reply",layout,"bits=%#x expected simple id=%#x expected=%#x bytes=%u expected=%zu version=%u expected=%u opcode=%u expected=%u request=%llu expected=%llu",
        r->header.msgh_bits,r->header.msgh_id,GPUD_GPU_REPLY_ID,r->header.msgh_size,sizeof(*r),r->version,GPUD_GPU_VERSION,r->opcode,call->opcode,
        (unsigned long long)r->data.request_id,(unsigned long long)request_id)) {
        mach_msg_destroy(&r->header); transport_ok=false; return false;
    }
    *out=r->data;
    return check("server version",r->data.server_version==GPUD_GPU_VERSION && !r->data.reserved,
        "server_version=%#x expected=%#x reserved=%u expected=0",r->data.server_version,GPUD_GPU_VERSION,r->data.reserved);
}
static bool rpc_fenced(struct gpud_gpu_call *call,mach_port_t surface,const mach_port_t *inputs,const mach_port_t *outputs,struct gpud_gpu_result_data *out,unsigned int expected)
{
    struct gpud_gpu_result_data reply;
    if (!out) out=&reply;
    if (!rpc_exchange(call,surface,inputs,outputs,out)) return false;
    return check("operation",out->result==expected,"opcode=%u result=%u expected=%u",call->opcode,out->result,expected);
}
static bool rpc(struct gpud_gpu_call *call,mach_port_t surface,struct gpud_gpu_result_data *out,unsigned int expected)
{
    return rpc_fenced(call,surface,NULL,NULL,out,expected);
}
static IOSurfaceTimelineRef fence_input,fence_output;
static bool fence_abort;
static mach_port_t fence_ports[FENCE_TEST_PORTS];
static uint64_t fence_sequence;
static bool fence_submission,fence_hold;
static mach_port_t fence_surface;
static bool worker_gate(bool send_ready);
static void fence_client_close(void)
{
    fence_submission=false;
    if (fence_input) CFRelease(fence_input);
    if (fence_output) CFRelease(fence_output);
    fence_input=fence_output=NULL;
    for (unsigned int i=0;i<FENCE_TEST_PORTS;i++) {
        if (MACH_PORT_VALID(fence_ports[i])) mach_port_deallocate(mach_task_self(),fence_ports[i]);
        fence_ports[i]=MACH_PORT_NULL;
    }
    fence_surface=MACH_PORT_NULL;
}
static bool simple(unsigned int opcode,unsigned int handle)
{
    struct gpud_gpu_call c={.opcode=opcode}; c.args.wait.handle=handle;
    return rpc(&c,MACH_PORT_NULL,NULL,0);
}
static bool param(unsigned int id,uint64_t *value)
{
    struct gpud_gpu_call c={.opcode=GPUD_GPU_GET_PARAM}; c.args.param.param=id;
    struct gpud_gpu_result_data r={0};
    if (!rpc(&c,0,&r,0)) return false;
    *value=r.args.param.value; return true;
}
static bool get_stats(struct gpud_gpu_stats *s)
{
    struct gpud_gpu_call c={.opcode=GPUD_GPU_STATS};
    struct gpud_gpu_result_data r;
    if (!rpc(&c,0,&r,0)) return false;
    *s=r.stats; return true;
}
static bool get_limits(struct gpud_gpu_memory_limits *limits)
{
    struct gpud_gpu_call c={.opcode=GPUD_GPU_GET_MEMORY_LIMITS};
    struct gpud_gpu_result_data r;
    if (!rpc(&c,0,&r,0)) return false;
    *limits=r.args.memory_limits;
    return check("session buffer limit",limits->max_bos==GPUD_GPU_MAX_SESSION_BOS,
        "max_bos=%u expected=%u",limits->max_bos,GPUD_GPU_MAX_SESSION_BOS);
}
static bool unavailable_backend(void)
{
    struct gpud_gpu_call c={.opcode=GPUD_GPU_HELLO};
    struct gpud_gpu_result_data r={0};
    if (!rpc(&c,0,&r,0)) return false;
    bool valid=check("GPU unavailable capability",!(r.capabilities&GPUD_GPU_CAP_AVAILABLE),
        "capabilities=%#llx unavailable_bit=%#llx expected available=0",(unsigned long long)r.capabilities,GPUD_GPU_CAP_AVAILABLE);
    c=(struct gpud_gpu_call){.opcode=GPUD_GPU_OPEN};
    if (!rpc(&c,0,&r,GPUD_GPU_NODEV)) {
        valid=false;
        if (transport_ok && !r.result) session=r.session;
    }
    struct gpud_gpu_stats s;
    if (!get_stats(&s)) return false;
    return check("GPU unavailable state",!s.sessions && !s.bos && !s.jobs && !s.ptes && !s.buffers && !s.imports && !s.bytes && s.timeline_refs==baseline.timeline_refs && s.power_state==GPUD_GPU_POWER_UNKNOWN,
        "sessions=%llu bos=%llu jobs=%llu ptes=%llu buffers=%llu imports=%llu bytes=%llu expected=0,0,0,0,0,0,0 timeline_refs=%llu expected=%llu power=%u expected=%u",
        (unsigned long long)s.sessions,(unsigned long long)s.bos,(unsigned long long)s.jobs,(unsigned long long)s.ptes,(unsigned long long)s.buffers,(unsigned long long)s.imports,
        (unsigned long long)s.bytes,(unsigned long long)s.timeline_refs,(unsigned long long)baseline.timeline_refs,s.power_state,GPUD_GPU_POWER_UNKNOWN) && valid;
}
static bool admission_denied(void)
{
    const unsigned int opcodes[]={GPUD_GPU_HELLO,GPUD_GPU_STATS,GPUD_GPU_GET_BACKEND,GPUD_GPU_GET_MEMORY_LIMITS,GPUD_GPU_OPEN};
    const union gpud_gpu_args empty_args={0};
    const struct gpud_gpu_stats empty_stats={0};
    bool valid=true;
    for (unsigned int i=0;i<sizeof(opcodes)/sizeof(opcodes[0]) && transport_ok;i++) {
        struct gpud_gpu_call c={.opcode=opcodes[i]};
        struct gpud_gpu_result_data r={0};
        bool refused=rpc(&c,0,&r,GPUD_GPU_ACCESS);
        if (c.opcode==GPUD_GPU_OPEN && !r.result) session=r.session;
        printf("gputest: admission opcode=%u result=%u expected=%u session=%llu expected=0\n",
            c.opcode,r.result,GPUD_GPU_ACCESS,(unsigned long long)r.session);
        valid=check("denied payload",!r.session && !r.handle && !r.job && !r.address && !r.length &&
            !memcmp(&r.args,&empty_args,sizeof(empty_args)) && !memcmp(&r.stats,&empty_stats,sizeof(empty_stats)),
            "opcode=%u session=%llu handle=%u expected no resources or statistics",c.opcode,(unsigned long long)r.session,r.handle) && refused && valid;
    }
    return valid;
}
static void print_stats(const char *label,const struct gpud_gpu_stats *s)
{
    printf("gputest: %s sessions=%llu bos=%llu jobs=%llu ptes=%llu buffers=%llu imports=%llu bytes=%llu resets=%llu power=%u soc=%u timeline_refs=%llu\n",label,
        (unsigned long long)s->sessions,(unsigned long long)s->bos,(unsigned long long)s->jobs,(unsigned long long)s->ptes,
        (unsigned long long)s->buffers,(unsigned long long)s->imports,(unsigned long long)s->bytes,(unsigned long long)s->resets,s->power_state,s->soc,(unsigned long long)s->timeline_refs);
}
static uint32_t panfrost_product;
static bool open_session(void)
{
    if (!backend_info()) return false;
    if (!check("supported backend",backend_driver==GPUD_GPU_DRIVER_V3D || backend_driver==GPUD_GPU_DRIVER_PANFROST,
        "driver=%u expected=1|2",backend_driver)) return false;
    struct gpud_gpu_call c={.opcode=GPUD_GPU_OPEN};
    struct gpud_gpu_result_data r;
    if (!rpc(&c,0,&r,0)) return false;
    session=r.session;
    if (!check("session",session!=0,"session=%llu expected nonzero",(unsigned long long)session)) return false;
    if (backend_driver==GPUD_GPU_DRIVER_PANFROST) {
        c=(struct gpud_gpu_call){.opcode=GPUD_GPU_PANFROST_GET_PARAM};
        if (!rpc(&c,0,&r,0)) return false;
        printf("gputest: pid=%d session=%llu Panfrost product=%#llx\n",getpid(),(unsigned long long)session,(unsigned long long)r.args.param.value);
        panfrost_product=(uint32_t)r.args.param.value;
        return check("Panfrost product",r.args.param.value!=0,"product=%#llx expected nonzero",(unsigned long long)r.args.param.value);
    }
    uint64_t ident1,ident3;
    if (!param(GPUD_GPU_PARAM_HUB_IDENT1,&ident1) || !param(GPUD_GPU_PARAM_HUB_IDENT3,&ident3)) return false;
    v3d_ver=(int)((ident1&15)*10+((ident1>>4)&15)); revision=(int)((ident3>>8)&255);
    if (!check("GPU version",v3d_ver==42 || v3d_ver==71,"version=%d expected=42|71 ident1=%#llx ident3=%#llx",v3d_ver,(unsigned long long)ident1,(unsigned long long)ident3)) return false;
    printf("gputest: pid=%d session=%llu V3D=%d revision=%d\n",getpid(),(unsigned long long)session,v3d_ver,revision);
    uint64_t mask,bits,debug;
    if (!param(GPUD_GPU_PARAM_DMA_MASK,&mask) || !param(GPUD_GPU_PARAM_PA_BITS,&bits) ||
        !param(GPUD_GPU_PARAM_MMU_DEBUG,&debug)) return false;
    unsigned int effective=bits>36?36:(unsigned int)bits;
    if (!check("GPU DMA reach",bits>=30 && bits<=45 && mask==((1ULL<<effective)-1) && bits==30+((debug>>8)&15),
        "raw=%#llx reported_bits=%llu effective_bits=%u mask=%#llx expected=(1<<min(bits,36))-1 and bits=30+raw[11:8]",
        (unsigned long long)debug,(unsigned long long)bits,effective,(unsigned long long)mask)) return false;
    printf("gputest: DMA reach V3D=%d raw=%#llx PA_bits=%llu PTE_bits=36 effective_bits=%u mask=%#llx bytes=%llu\n",
        v3d_ver,(unsigned long long)debug,(unsigned long long)bits,effective,(unsigned long long)mask,(unsigned long long)(mask+1));
    return true;
}
static void disconnect_service(void)
{
    if (session && transport_ok) { simple(GPUD_GPU_CLOSE,0); session=0; }
    if (server_port) client_watch_dead(server_port,MACH_PORT_NULL);
    if (event_port) {
        client_drain_notifications(event_port);
        mach_port_mod_refs(mach_task_self(),event_port,MACH_PORT_RIGHT_RECEIVE,-1);
        mach_port_deallocate(mach_task_self(),event_port);
    }
    if (reply_port) mach_port_mod_refs(mach_task_self(),reply_port,MACH_PORT_RIGHT_RECEIVE,-1);
    if (server_port) mach_port_deallocate(mach_task_self(),server_port);
    event_port=reply_port=server_port=MACH_PORT_NULL;
}
static bool bo_lock(struct bo *b)
{
    if (b->locked) return true;
    kern_return_t error=IOSurfaceLock(b->surface,0,NULL);
    if (!check("surface lock",!error,"handle=%u result=%#x expected=0",b->handle,error)) return false;
    __asm__ volatile("dsb sy" ::: "memory");
    b->locked=true; return true;
}
static bool bo_unlock(struct bo *b)
{
    if (!b->locked) return true;
    __asm__ volatile("dsb sy" ::: "memory");
    kern_return_t error=IOSurfaceUnlock(b->surface,0,NULL);
    if (!error) b->locked=false;
    return check("surface unlock",!error,"handle=%u result=%#x expected=0",b->handle,error);
}
static bool bo_surface(uint32_t size,struct bo *b)
{
    memset(b,0,sizeof(*b)); size=(size+16383)&~16383U;
    CFMutableDictionaryRef props=CFDictionaryCreateMutable(NULL,0,&kCFTypeDictionaryKeyCallBacks,&kCFTypeDictionaryValueCallBacks);
    if (!check("surface dictionary",props!=NULL,"properties=%p expected non-NULL",props)) return false;
    const CFStringRef keys[]={kIOSurfaceAllocSize,kIOSurfaceWidth,kIOSurfaceHeight,kIOSurfaceBytesPerRow,kIOSurfaceBytesPerElement,CFSTR("IOSurfaceCacheMode")};
    const int64_t values[]={size,1024,size/4096,4096,4,4};
    bool valid=true;
    for (unsigned int i=0;i<sizeof(keys)/sizeof(keys[0]);i++) {
        CFNumberRef n=CFNumberCreate(NULL,kCFNumberSInt64Type,&values[i]);
        if (!check("surface property",n!=NULL,"index=%u number=%p expected non-NULL value=%lld",i,n,values[i])) { valid=false; break; }
        CFDictionarySetValue(props,keys[i],n); CFRelease(n);
    }
    if (valid) b->surface=IOSurfaceCreate(props);
    CFRelease(props);
    if (!check("surface create",b->surface!=NULL,"surface=%p expected non-NULL bytes=%u cache=4",b->surface,size)) return false;
    size_t actual=IOSurfaceGetAllocSize(b->surface);
    b->map=IOSurfaceGetBaseAddress(b->surface);
    if (!check("surface mapping",actual==size && b->map,"bytes=%zu expected=%u address=%p expected non-NULL",actual,size,b->map)) return false;
    b->size=size; b->port=IOSurfaceCreateMachPort(b->surface);
    return check("surface port",MACH_PORT_VALID(b->port),"port=%u expected valid",b->port);
}
static bool bo_new(uint32_t size,struct bo *b)
{
    if (!bo_surface(size,b)) return false;
    size=b->size;
    struct gpud_gpu_call c={.opcode=GPUD_GPU_IMPORT_SURFACE}; struct gpud_gpu_result_data r;
    if (!rpc(&c,b->port,&r,0)) return false;
    b->handle=r.handle; b->offset=(uint32_t)r.address;
    return check("surface import",r.handle && r.length==size && r.address && !(r.address&4095) && r.address+size<=1ULL<<32,
        "handle=%u expected nonzero bytes=%llu expected=%u GPU_address=%#llx expected nonzero aligned 4096 and end<=2^32",r.handle,(unsigned long long)r.length,size,(unsigned long long)r.address) && bo_lock(b);
}
static bool bo_existing(mach_port_t port,struct bo *b)
{
    memset(b,0,sizeof(*b));
    b->surface=IOSurfaceLookupFromMachPort(port);
    if (!check("shared surface lookup",b->surface!=NULL,"port=%u expected surface",port)) return false;
    size_t size=IOSurfaceGetAllocSize(b->surface);
    b->map=IOSurfaceGetBaseAddress(b->surface);
    if (!check("shared surface size",size>=65536 && size<=allocation_limit && b->map,"bytes=%zu expected=65536..%llu",size,allocation_limit)) return false;
    b->size=(uint32_t)size;
    if (!check("shared surface right",!mach_port_mod_refs(mach_task_self(),port,MACH_PORT_RIGHT_SEND,1),"port=%u expected retained",port)) return false;
    b->port=port;
    struct gpud_gpu_call call={.opcode=GPUD_GPU_IMPORT_SURFACE}; struct gpud_gpu_result_data reply;
    if (!rpc(&call,port,&reply,0)) return false;
    b->handle=reply.handle; b->offset=(uint32_t)reply.address;
    return check("shared GPU import",reply.handle && reply.length==size && reply.address && reply.address+size<=1ULL<<32,
        "handle=%u bytes=%llu address=%#llx",reply.handle,(unsigned long long)reply.length,(unsigned long long)reply.address) && bo_lock(b);
}
static void bo_free(struct bo *b)
{
    if (b->locked) bo_unlock(b);
    if (b->handle && transport_ok) simple(GPUD_GPU_RELEASE_BO,b->handle);
    if (b->port) mach_port_deallocate(mach_task_self(),b->port);
    if (b->surface) CFRelease(b->surface);
    memset(b,0,sizeof(*b));
}
static bool wait_bo(uint32_t handle,uint64_t timeout,unsigned int expected)
{
    struct gpud_gpu_call c={.opcode=GPUD_GPU_WAIT_BO}; c.args.wait.handle=handle; c.args.wait.timeout_ns=timeout;
    struct gpud_gpu_result_data r;
    if (!rpc(&c,0,&r,expected)) return false;
    return check("WaitBO remaining timeout",r.args.wait.timeout_ns<=timeout,"remaining=%llu expected<=%llu",(unsigned long long)r.args.wait.timeout_ns,(unsigned long long)timeout);
}
static bool complete_status(uint64_t job,uint64_t wanted_cookie,int expected)
{
    union { struct gpud_gpu_event event; unsigned char bytes[sizeof(struct gpud_gpu_event)+sizeof(mach_msg_max_trailer_t)]; } incoming;
    memset(&incoming,0,sizeof(incoming));
    kern_return_t error=mach_msg(&incoming.event.header,CLIENT_DEATH_RECEIVE,0,sizeof(incoming),event_port,20000,MACH_PORT_NULL);
    if (!check("job completion",!error,"job=%llu result=%#x expected=0",(unsigned long long)job,error)) return false;
    int death=client_death_notice(&incoming.event.header,sizeof(incoming),server_port);
    if (death) {
        mach_msg_destroy(&incoming.event.header); transport_ok=false;
        return check("daemon connection",false,"notification=%d expected live service",death);
    }
    struct gpud_gpu_event *e=&incoming.event;
    bool shape=!(e->header.msgh_bits&MACH_MSGH_BITS_COMPLEX) && e->header.msgh_id==GPUD_GPU_EVENT_ID && e->header.msgh_size==sizeof(*e) &&
        e->version==GPUD_GPU_VERSION && e->kind==GPUD_GPU_COMPLETE && e->session==session && e->job==job && e->cookie==wanted_cookie && !e->reserved;
    bool valid=check("completion layout",shape,"bits=%#x expected simple id=%#x expected=%#x bytes=%u expected=%zu version=%u expected=%u kind=%u expected=%u session=%llu expected=%llu job=%llu expected=%llu cookie=%llu expected=%llu reserved=%u expected=0",
        e->header.msgh_bits,e->header.msgh_id,GPUD_GPU_EVENT_ID,e->header.msgh_size,sizeof(*e),e->version,GPUD_GPU_VERSION,e->kind,GPUD_GPU_COMPLETE,
        (unsigned long long)e->session,(unsigned long long)session,(unsigned long long)e->job,(unsigned long long)job,(unsigned long long)e->cookie,(unsigned long long)wanted_cookie,e->reserved);
    valid=check("completion status",expected<0?(e->result==0 || e->result==5 || e->result==62 || e->result==110 || e->result==125):e->result==(unsigned int)expected,
        "job=%llu result=%u expected=%d or reset errors when negative",(unsigned long long)job,e->result,expected) && valid;
    if (fence_submission) {
        kern_return_t waited=IOSurfaceTimelineWait(fence_output,fence_sequence,0,1000000000ULL);
        valid=check(fence_abort?"failed output point":"completed output point",waited==(fence_abort?kIOReturnAborted:KERN_SUCCESS),
            "value=%llu reached=%llu result=%#x",(unsigned long long)fence_sequence,(unsigned long long)IOSurfaceTimelineGetValue(fence_output),waited) && valid;
    }
    mach_msg_destroy(&e->header); return valid;
}
static bool complete(uint64_t job,uint64_t wanted_cookie,bool hung)
{ return complete_status(job,wanted_cookie,hung?-1:fence_abort?GPUD_GPU_CANCELLED:0); }
static bool submit(struct gpud_gpu_call *c,struct gpud_gpu_result_data *r)
{
    c->cookie=++cookie;
    mach_port_t input[1]={fence_ports[0]},output[1]={fence_ports[1]};
    uint64_t point=0;
    if (fence_submission) {
        point=++fence_sequence;
        if (!fence_hold && !check("input promise",!IOSurfaceTimelineAddPending(fence_input,point),"value=%llu expected pending",(unsigned long long)point)) return false;
        c->in_fence_count=c->out_fence_count=1;
        c->in_values[0]=c->out_values[0]=point;
    }
    if (!rpc_fenced(c,0,input,output,r,0)) return false;
    bool valid=check("submit ticket",r->job && r->cookie==c->cookie,"job=%llu expected nonzero cookie=%llu expected=%llu",(unsigned long long)r->job,(unsigned long long)r->cookie,(unsigned long long)c->cookie);
    if (valid && fence_submission) {
        valid=check("output promised before submit reply",IOSurfaceTimelineGetPendingValue(fence_output)>=point,
            "pending=%llu minimum=%llu",(unsigned long long)IOSurfaceTimelineGetPendingValue(fence_output),(unsigned long long)point) &&
            check("input wait blocks execution",IOSurfaceTimelineGetValue(fence_output)<point,
            "reached=%llu maximum_exclusive=%llu",(unsigned long long)IOSurfaceTimelineGetValue(fence_output),(unsigned long long)point);
        uint32_t bo=c->opcode==GPUD_GPU_SUBMIT_TFU?c->args.tfu.bo_handles[0]:c->bo_count?c->bos[0]:0;
        if (valid && bo) valid=wait_bo(bo,0,GPUD_GPU_TIME);
        if (valid && fence_hold) valid=worker_gate(true);
        else if (valid) valid=check("input signal",!IOSurfaceTimelineSignal(fence_input,point),"value=%llu expected reached",(unsigned long long)point);
    }
    return valid;
}
static bool panfrost_prepare(struct bo *code,struct bo *destination,uint32_t offset,uint32_t first,uint32_t second)
{
    if (!check("Panfrost destination range",offset<=destination->size && 12<=destination->size-offset && !(offset&3),
        "offset=%u bytes=%u expected aligned range",offset,destination->size)) return false;
    if (!check("Panfrost job chain",panfrost_write_chain(panfrost_product,(uint32_t *)code->map,code->size,code->offset,
        (uint64_t)destination->offset+offset,first,second),"chain=%#x destination=%#x offset=%u",code->offset,destination->offset,offset)) return false;
    return bo_unlock(code) && bo_unlock(destination);
}
static bool panfrost_sample(struct bo *destination,uint32_t offset,uint32_t first,uint32_t second,uint32_t guard)
{
    struct bo code={0}; bool valid=false;
    if (!bo_new(4096,&code) || !bo_lock(destination)) goto out;
    if (!check("Panfrost sample range",offset<=destination->size && 12<=destination->size-offset && !(offset&3),
        "offset=%u bytes=%u expected aligned range",offset,destination->size)) goto out;
    volatile uint32_t *words=(volatile uint32_t *)(destination->map+offset);
    words[0]=~first; words[1]=~second;
    if (!panfrost_prepare(&code,destination,offset,first,second)) goto out;
    struct gpud_gpu_call call={.opcode=GPUD_GPU_PANFROST_SUBMIT,.bo_count=2,.bos={code.handle,destination->handle}};
    call.args.panfrost_submit=(struct gpud_gpu_panfrost_submit){.jc=code.offset,.bo_handle_count=2};
    struct gpud_gpu_result_data reply;
    if (!submit(&call,&reply) || !complete(reply.job,call.cookie,false)) goto out;
    if (fence_abort) { valid=true; goto out; }
    if (!wait_bo(destination->handle,1000000000,0) || !bo_lock(destination)) goto out;
    valid=check("Panfrost write-value chain",words[0]==first && words[1]==second && words[2]==guard,
        "values=%#x,%#x,%#x expected=%#x,%#x,%#x",words[0],words[1],words[2],first,second,guard);
out:
    bo_free(&code); return valid;
}
static bool panfrost_job(unsigned int round)
{
    struct bo destination={0}; bool valid=false;
    if (!(fence_surface?bo_existing(fence_surface,&destination):bo_new(4096,&destination))) goto out;
    memset(destination.map,0xa5,destination.size);
    valid=panfrost_sample(&destination,0,0x10203040U^round,0xfedcba98U^round,0xa5a5a5a5U);
out:
    bo_free(&destination); return valid;
}
static bool panfrost_queued(unsigned int action)
{
    struct bo code={0},destination={0}; IOSurfaceTimelineRef input=NULL,output=NULL;
    mach_port_t input_port=0,output_port=0;
    bool valid=false,closed=false,saved_fences=fence_submission;
    fence_submission=false;
    input=IOSurfaceTimelineCreate(0); output=IOSurfaceTimelineCreate(0);
    if (!check("queued timelines",input && output,"input=%p output=%p expected timelines",input,output)) goto out;
    input_port=IOSurfaceTimelineCreateMachPort(input); output_port=IOSurfaceTimelineCreateMachPort(output);
    if (!check("queued timeline rights",MACH_PORT_VALID(input_port) && MACH_PORT_VALID(output_port),"input=%u output=%u expected valid",input_port,output_port) ||
        !check("queued input promise",!IOSurfaceTimelineAddPending(input,1),"expected pending value=1") ||
        !bo_new(4096,&code) || !bo_new(4096,&destination)) goto out;
    memset(destination.map,0xa5,destination.size);
    if (!panfrost_prepare(&code,&destination,0,0x12345678U,0x90abcdefU)) goto out;
    struct gpud_gpu_call call={.opcode=GPUD_GPU_PANFROST_SUBMIT,.cookie=++cookie,.bo_count=2,.bos={code.handle,destination.handle},
        .in_fence_count=1,.out_fence_count=1,.in_values={1},.out_values={1}};
    call.args.panfrost_submit=(struct gpud_gpu_panfrost_submit){.jc=code.offset,.bo_handle_count=2};
    struct gpud_gpu_result_data reply;
    if (!rpc_fenced(&call,0,&input_port,&output_port,&reply,0) ||
        !check("queued output promise",reply.job && IOSurfaceTimelineGetPendingValue(output)==1 && !IOSurfaceTimelineGetValue(output),
        "job=%llu pending=%llu reached=%llu expected nonzero,1,0",(unsigned long long)reply.job,
        (unsigned long long)IOSurfaceTimelineGetPendingValue(output),(unsigned long long)IOSurfaceTimelineGetValue(output)) ||
        !wait_bo(destination.handle,0,GPUD_GPU_TIME)) goto out;
    if (action==2) {
        char ready='R'; ssize_t n=write(3,&ready,1);
        if (!check("queued kill readiness",n==1,"bytes=%ld expected=1 errno=%d",(long)n,errno)) goto out;
        for (;;) pause();
    }
    uint32_t old_handle=destination.handle;
    if (!simple(GPUD_GPU_RELEASE_BO,code.handle)) goto out;
    code.handle=0;
    if (!simple(GPUD_GPU_RELEASE_BO,destination.handle)) goto out;
    destination.handle=0;
    if (!wait_bo(old_handle,0,GPUD_GPU_NOENT)) goto out;
    if (action==1) {
        if (!simple(GPUD_GPU_CLOSE,0)) goto out;
        closed=true;
        valid=complete_status(reply.job,call.cookie,GPUD_GPU_CANCELLED);
        session=0;
    } else {
        if (!check("release queued gate",!IOSurfaceTimelineSignal(input,1),"expected reached value=1")) goto out;
        valid=complete_status(reply.job,call.cookie,0);
    }
    kern_return_t waited=IOSurfaceTimelineWait(output,1,0,1000000000ULL);
    valid=check(action==1?"queued output fails":"queued output resolves",waited==(action==1?kIOReturnAborted:KERN_SUCCESS),
        "result=%#x reached=%llu expected=1",waited,(unsigned long long)IOSurfaceTimelineGetValue(output)) && valid;
    if (action==1) valid=check("close leaves input unreached",!IOSurfaceTimelineGetValue(input),"reached=%llu expected=0",(unsigned long long)IOSurfaceTimelineGetValue(input)) && valid;
    if (!bo_lock(&destination)) { valid=false; goto out; }
    const volatile uint32_t *words=(const volatile uint32_t *)destination.map;
    valid=check("released backing stays valid",words[0]==(action==1?0xa5a5a5a5U:0x12345678U) &&
        words[1]==(action==1?0xa5a5a5a5U:0x90abcdefU) && words[2]==0xa5a5a5a5U,
        "action=%u values=%#x,%#x,%#x",action,words[0],words[1],words[2]) && valid;
    printf("gputest: Panfrost queued %s result=%s\n",action==1?"session close":"buffer release",valid?"passed":"failed");
out:
    bo_free(&code); bo_free(&destination);
    if (input_port) mach_port_deallocate(mach_task_self(),input_port);
    if (output_port) mach_port_deallocate(mach_task_self(),output_port);
    if (input) CFRelease(input);
    if (output) CFRelease(output);
    fence_submission=saved_fences;
    return valid && (!closed || open_session());
}
static bool cl_job(uint32_t clear,bool hang,int ready_fd,uint32_t perfmon)
{
    struct bo bos[6]={0};
    const uint32_t sizes[]={4096,4096,4096,512*1024,64*1024,FRAME*FRAME*4};
    bool valid=false;
    for (unsigned int i=0;i<6;i++) if (!bo_new(sizes[i],&bos[i])) goto out;
    memset(bos[5].map,0x5a,bos[5].size);
    struct cl b={&bos[0],bos[0].map},r={&bos[1],bos[1].map},ic={&bos[2],bos[2].map};
    emit_bcl(&b,hang); emit_rcl(&r,&ic,&bos[3],&bos[5],clear);
    struct gpud_gpu_call c={.opcode=GPUD_GPU_SUBMIT_CL,.bo_count=6};
    c.args.cl=(struct gpud_gpu_submit_cl){.bcl_start=bos[0].offset,.bcl_end=cl_addr(&b),.rcl_start=bos[1].offset,.rcl_end=cl_addr(&r),
        .qma=bos[3].offset,.qms=bos[3].size,.qts=bos[4].offset,.bo_handle_count=6,.perfmon_id=perfmon};
    for (unsigned int i=0;i<6;i++) { c.bos[i]=bos[i].handle; if (!bo_unlock(&bos[i])) goto out; }
    struct gpud_gpu_result_data reply;
    if (!submit(&c,&reply)) goto out;
    if (ready_fd>=0) {
        char ready='R'; ssize_t n=write(ready_fd,&ready,1);
        if (!check("in-flight readiness",n==1,"bytes=%ld expected=1 errno=%d",(long)n,errno)) goto out;
        for (;;) pause();
    }
    if (hang && !wait_bo(bos[5].handle,0,GPUD_GPU_TIME)) goto out;
    if (!complete(reply.job,c.cookie,hang) || !wait_bo(bos[5].handle,1000000000,0)) goto out;
    if (!hang) {
        if (!bo_lock(&bos[5])) goto out;
        const volatile uint32_t *pixels=(const volatile uint32_t *)bos[5].map;
        unsigned int bad=0;
        for (unsigned int i=0;i<FRAME*FRAME;i++) if (pixels[i]!=clear) {
            if (bad++<4) check("CL pixel",false,"word=%u value=%#x expected=%#x",i,pixels[i],clear);
        }
        if (!check("CL image",!bad,"wrong_words=%u expected=0 words=%u",bad,FRAME*FRAME)) goto out;
    }
    valid=true;
out:
    for (unsigned int i=0;i<6;i++) bo_free(&bos[i]);
    return valid;
}
static bool tfu_job(unsigned int round)
{
    if (backend_driver==GPUD_GPU_DRIVER_PANFROST) return panfrost_job(round);
    const unsigned int width=128,height=96,words=width*height;
    struct bo src={0},dst={0}; bool valid=false;
    if (!bo_new(words*4,&src) || !(fence_surface?bo_existing(fence_surface,&dst):bo_new(words*4+4096,&dst))) goto out;
    uint32_t *s=(uint32_t *)src.map; volatile uint32_t *d=(volatile uint32_t *)dst.map;
    for (unsigned int i=0;i<words;i++) s[i]=i*2654435761U+round;
    memset(dst.map,0xa5,dst.size);
    struct gpud_gpu_call c={.opcode=GPUD_GPU_SUBMIT_TFU};
    c.args.tfu.bo_handles[0]=dst.handle; c.args.tfu.bo_handles[1]=src.handle;
    if (!check("TFU arguments",tfu_args(&c.args.tfu,src.offset,dst.offset,width,height),"version=%d expected=42|71 width=%u expected multiple 32 height=%u expected multiple 8",v3d_ver,width,height)) goto out;
    if (!bo_unlock(&src) || !bo_unlock(&dst)) goto out;
    struct gpud_gpu_result_data reply;
    if (!submit(&c,&reply) || !complete(reply.job,c.cookie,false)) goto out;
    if (fence_abort) { valid=true; goto out; }
    if (!wait_bo(dst.handle,1000000000,0) || !bo_lock(&dst) || !bo_lock(&src)) goto out;
    unsigned int bad=0;
    for (unsigned int i=0;i<words;i++) {
        unsigned int offset=tfu_out_word(i,width,height);
        if (d[offset]!=s[i] && bad++<4) check("TFU word",false,"image_word=%u output_word=%u value=%#x expected=%#x",i,offset,d[offset],s[i]);
    }
    if (!check("TFU copy",!bad,"wrong_words=%u expected=0 words=%u",bad,words) ||
        !check("TFU guard",d[words]==0xa5a5a5a5U,"value=%#x expected=%#x",d[words],0xa5a5a5a5U)) goto out;
    valid=true;
out:
    bo_free(&src); bo_free(&dst); return valid;
}
static void csd_args(struct gpud_gpu_submit_csd *c,const struct bo *code,const struct bo *uniforms)
{
    c->cfg[0]=c->cfg[1]=c->cfg[2]=1U<<16;
    c->cfg[3]=(1U<<8)|1;
    c->cfg[4]=csd_cfg4(1,revision);
    c->cfg[5]=code->offset|7;
    c->cfg[6]=uniforms->offset;
}
static bool csd_job(void)
{
    struct bo code={0},uniforms={0}; bool valid=false;
    if (!bo_new(4096,&code) || !bo_new(4096,&uniforms)) goto out;
    memcpy(code.map,csd_shader(),CSD_SHADER_SIZE); memset(uniforms.map,0xa5,uniforms.size);
    if (!bo_unlock(&code) || !bo_unlock(&uniforms)) goto out;
    struct gpud_gpu_call c={.opcode=GPUD_GPU_SUBMIT_CSD,.bo_count=2,.bos={code.handle,uniforms.handle}};
    csd_args(&c.args.csd,&code,&uniforms); c.args.csd.bo_handle_count=2;
    struct gpud_gpu_result_data reply;
    if (!submit(&c,&reply) || !complete(reply.job,c.cookie,false) || !wait_bo(uniforms.handle,1000000000,0) || !bo_lock(&uniforms) || !bo_lock(&code)) goto out;
    valid=check("CSD shader",!memcmp(code.map,csd_shader(),CSD_SHADER_SIZE),"shader_changed=%d expected=0 bytes=%zu",memcmp(code.map,csd_shader(),CSD_SHADER_SIZE),CSD_SHADER_SIZE);
    const volatile uint32_t *u=(const volatile uint32_t *)uniforms.map;
    for (unsigned int i=0;i<uniforms.size/4;i++) if (u[i]!=0xa5a5a5a5U) { valid=check("CSD uniforms guard",false,"word=%u value=%#x expected=%#x",i,u[i],0xa5a5a5a5U); break; }
out:
    bo_free(&code); bo_free(&uniforms); return valid;
}
static uint64_t append(struct gpud_gpu_call *c,const void *data,unsigned int bytes)
{
    unsigned int offset=(c->blob_size+7)&~7U;
    if (offset<8) offset=8;
    if (bytes>GPUD_GPU_MAX_BLOB-offset) abort();
    memcpy(c->blob+offset,data,bytes); c->blob_size=offset+bytes;
    return offset;
}
static void cpu_init(struct gpud_gpu_call *c,unsigned int id,const void *extension,unsigned int bytes,const uint32_t *bos,unsigned int count)
{
    memset(c,0,sizeof(*c)); c->opcode=GPUD_GPU_SUBMIT_CPU; c->bo_count=count;
    if (count) memcpy(c->bos,bos,count*4);
    c->args.cpu.flags=GPUD_GPU_SUBMIT_EXTENSION; c->args.cpu.bo_handle_count=count;
    c->args.cpu.extensions=append(c,extension,bytes);
    ((struct gpud_gpu_extension *)(c->blob+c->args.cpu.extensions))->id=id;
}
static bool cpu_run(struct gpud_gpu_call *c)
{
    struct gpud_gpu_result_data reply;
    return submit(c,&reply) && complete(reply.job,c->cookie,false);
}
static bool cpu_jobs(void)
{
    uint64_t supported;
    if (!param(GPUD_GPU_PARAM_SUPPORTS_CPU,&supported)) return false;
    if (!check("CPU queue",supported==1,"supports_cpu=%llu expected=1",(unsigned long long)supported)) return false;
    struct bo q={0},d={0},code={0},uniforms={0},wg={0};
    uint32_t queries[3]={0},mon=0; bool valid=false;
    for (unsigned int i=0;i<3;i++) {
        struct gpud_gpu_call c={.opcode=GPUD_GPU_QUERY_CREATE}; struct gpud_gpu_result_data r;
        if (!rpc(&c,0,&r,0)) goto out;
        queries[i]=r.handle;
        if (!check("query handle",queries[i]!=0,"index=%u handle=%u expected nonzero",i,queries[i])) goto out;
    }
    if (!bo_new(4096,&q) || !bo_new(4096,&d)) goto out;
    memset(q.map,0x5a,q.size); memset(d.map,0xa5,d.size);
    if (!bo_unlock(&q) || !bo_unlock(&d)) goto out;
    const uint32_t offsets[]={0,8};
    struct gpud_gpu_call c;
    struct gpud_gpu_timestamp_query timestamp={.count=2};
    cpu_init(&c,GPUD_GPU_EXT_TIMESTAMP,&timestamp,sizeof(timestamp),&q.handle,1);
    struct gpud_gpu_timestamp_query *t=(void *)(c.blob+c.args.cpu.extensions);
    t->offsets=append(&c,offsets,sizeof(offsets)); t->syncs=append(&c,queries,2*4);
    if (!cpu_run(&c) || !bo_lock(&q)) goto out;
    volatile uint64_t *q64=(volatile uint64_t *)q.map,*d64=(volatile uint64_t *)d.map;
    uint64_t time=q64[0];
    if (!check("timestamp",time && time!=0x5a5a5a5a5a5a5a5aULL && q64[1]==0 && q64[2]==0x5a5a5a5a5a5a5a5aULL,
        "values=%#llx,%#llx,%#llx expected nonzero changed,0,%#llx",(unsigned long long)time,(unsigned long long)q64[1],(unsigned long long)q64[2],0x5a5a5a5a5a5a5a5aULL) || !bo_unlock(&q)) goto out;
    uint32_t copy_bos[]={d.handle,q.handle};
    struct gpud_gpu_copy_timestamp_query copy={.do_64bit=1,.availability_bit=1,.stride=16,.count=2};
    cpu_init(&c,GPUD_GPU_EXT_COPY_TIMESTAMP,&copy,sizeof(copy),copy_bos,2);
    struct gpud_gpu_copy_timestamp_query *copy_t=(void *)(c.blob+c.args.cpu.extensions);
    copy_t->offsets=append(&c,offsets,sizeof(offsets)); copy_t->syncs=append(&c,queries,2*4);
    if (!cpu_run(&c) || !bo_lock(&d)) goto out;
    if (!check("timestamp copy",d64[0]==time && d64[1]==1 && d64[2]==0 && d64[3]==1 && d64[4]==0xa5a5a5a5a5a5a5a5ULL,
        "values=%#llx,%#llx,%#llx,%#llx,%#llx expected=%#llx,1,0,1,%#llx",(unsigned long long)d64[0],(unsigned long long)d64[1],
        (unsigned long long)d64[2],(unsigned long long)d64[3],(unsigned long long)d64[4],(unsigned long long)time,0xa5a5a5a5a5a5a5a5ULL)) goto out;
    memset(d.map,0xa5,d.size); if (!bo_unlock(&d)) goto out;
    struct gpud_gpu_reset_timestamp_query reset={.count=2};
    cpu_init(&c,GPUD_GPU_EXT_RESET_TIMESTAMP,&reset,sizeof(reset),&q.handle,1);
    ((struct gpud_gpu_reset_timestamp_query *)(c.blob+c.args.cpu.extensions))->syncs=append(&c,queries,2*4);
    if (!cpu_run(&c) || !bo_lock(&q)) goto out;
    if (!check("timestamp reset",q64[0]==0 && q64[1]==0 && q64[2]==0x5a5a5a5a5a5a5a5aULL,"values=%#llx,%#llx,%#llx expected=0,0,%#llx",
        (unsigned long long)q64[0],(unsigned long long)q64[1],(unsigned long long)q64[2],0x5a5a5a5a5a5a5a5aULL) || !bo_unlock(&q)) goto out;
    c=(struct gpud_gpu_call){.opcode=GPUD_GPU_PERFMON_CREATE}; c.args.perfmon_create.ncounters=1;
    struct gpud_gpu_result_data result;
    if (!rpc(&c,0,&result,0)) goto out;
    mon=result.args.perfmon_create.id;
    if (!check("perfmon handle",mon!=0,"id=%u expected nonzero",mon)) goto out;
    c=(struct gpud_gpu_call){.opcode=GPUD_GPU_PERFMON_GET_COUNTER};
    if (!rpc(&c,0,&result,0)) goto out;
    if (!check("perfmon description",result.args.perfmon_counter.name[0] && memchr(result.args.perfmon_counter.name,0,64),
        "first_byte=%u expected nonzero terminator=%p expected non-NULL",result.args.perfmon_counter.name[0],memchr(result.args.perfmon_counter.name,0,64))) goto out;
    struct gpud_gpu_copy_performance_query perf_copy={.do_64bit=1,.do_partial=1,.availability_bit=1,.nperfmons=1,.ncounters=1,.count=1};
    cpu_init(&c,GPUD_GPU_EXT_COPY_PERFORMANCE,&perf_copy,sizeof(perf_copy),&d.handle,1);
    struct gpud_gpu_copy_performance_query *p=(void *)(c.blob+c.args.cpu.extensions);
    p->syncs=append(&c,&queries[2],4);
    uint64_t list=append(&c,&mon,4); p->kperfmon_ids=append(&c,&list,8);
    if (!cpu_run(&c) || !bo_lock(&d)) goto out;
    if (!check("performance copy",d64[0]!=0xa5a5a5a5a5a5a5a5ULL && d64[1]==0 && d64[2]==0xa5a5a5a5a5a5a5a5ULL,
        "values=%#llx,%#llx,%#llx expected changed,0,%#llx",(unsigned long long)d64[0],(unsigned long long)d64[1],(unsigned long long)d64[2],0xa5a5a5a5a5a5a5a5ULL) || !bo_unlock(&d)) goto out;
    struct gpud_gpu_reset_performance_query perf_reset={.count=1,.nperfmons=1};
    cpu_init(&c,GPUD_GPU_EXT_RESET_PERFORMANCE,&perf_reset,sizeof(perf_reset),NULL,0);
    struct gpud_gpu_reset_performance_query *pr=(void *)(c.blob+c.args.cpu.extensions);
    pr->syncs=append(&c,&queries[2],4); list=append(&c,&mon,4); pr->kperfmon_ids=append(&c,&list,8);
    if (!cpu_run(&c)) goto out;
    c=(struct gpud_gpu_call){.opcode=GPUD_GPU_PERFMON_GET_VALUES}; c.args.perfmon_values.id=mon;
    if (!rpc(&c,0,&result,0) || !check("reset perfmon value",result.args.values[0]==0,"value=%llu expected=0",(unsigned long long)result.args.values[0])) goto out;
    if (!cl_job(0xff20c040U,false,-1,mon)) goto out;
    c=(struct gpud_gpu_call){.opcode=GPUD_GPU_PERFMON_GET_VALUES}; c.args.perfmon_values.id=mon;
    if (!rpc(&c,0,&result,0)) goto out;
    if (!bo_new(4096,&code) || !bo_new(4096,&uniforms) || !bo_new(4096,&wg)) goto out;
    memcpy(code.map,csd_shader(),CSD_SHADER_SIZE); if (!bo_unlock(&code)) goto out;
    static const uint32_t counts[][3]={{1,1,1},{2,1,3},{0,1,1},{0x10000,1,1}};
    for (unsigned int i=0;i<sizeof(counts)/sizeof(counts[0]);i++) {
        if (!bo_lock(&uniforms) || !bo_lock(&wg)) goto out;
        uint32_t *u=(uint32_t *)uniforms.map;
        for (unsigned int j=0;j<3;j++) u[j]=0xdeadbeefU;
        memcpy(wg.map+64,counts[i],12);
        if (!bo_unlock(&uniforms) || !bo_unlock(&wg)) goto out;
        struct gpud_gpu_indirect_csd indirect={.indirect=uniforms.handle,.offset=64,.wg_size=1,.wg_uniform_offsets={0,1,2}};
        csd_args(&indirect.submit,&code,&uniforms);
        uint32_t bos[]={code.handle,uniforms.handle,wg.handle}; unsigned int count=i==1?3:2;
        indirect.submit.bo_handle_count=count;
        cpu_init(&c,GPUD_GPU_EXT_INDIRECT_CSD,&indirect,sizeof(indirect),&wg.handle,1);
        ((struct gpud_gpu_indirect_csd *)(c.blob+c.args.cpu.extensions))->submit.bo_handles=append(&c,bos,count*4);
        if (!cpu_run(&c) || !bo_lock(&uniforms)) goto out;
        for (unsigned int j=0;j<3;j++) {
            uint32_t want=i>=2?0xdeadbeefU:counts[i][j];
            if (!check("indirect CSD uniforms",u[j]==want,"case=%u word=%u value=%#x expected=%#x",i,j,u[j],want)) goto out;
        }
        if (!bo_unlock(&uniforms)) goto out;
    }
    valid=true;
out:
    if (mon) simple(GPUD_GPU_PERFMON_DESTROY,mon);
    for (unsigned int i=0;i<3;i++) if (queries[i]) simple(GPUD_GPU_QUERY_DESTROY,queries[i]);
    bo_free(&q); bo_free(&d); bo_free(&code); bo_free(&uniforms); bo_free(&wg);
    return valid;
}
static bool request_limit(void)
{
    struct gpud_gpu_call c={.opcode=GPUD_GPU_GET_PARAM,.bo_count=GPUD_GPU_MAX_BOS};
    if (!rpc(&c,0,NULL,GPUD_GPU_INVALID)) return false;
    c.bo_count++;
    return rpc(&c,0,NULL,GPUD_GPU_BIG);
}
static bool protocol_checks(void)
{
    struct gpud_gpu_call c={.opcode=GPUD_GPU_OPEN};
    if (!rpc(&c,0,NULL,GPUD_GPU_BUSY) || !request_limit()) return false;
    unsigned int param_opcode=backend_driver==GPUD_GPU_DRIVER_PANFROST?GPUD_GPU_PANFROST_GET_PARAM:GPUD_GPU_GET_PARAM;
    c=(struct gpud_gpu_call){.opcode=param_opcode,.blob_size=GPUD_GPU_MAX_BLOB+1};
    if (!rpc(&c,0,NULL,GPUD_GPU_BIG)) return false;
    c=(struct gpud_gpu_call){.opcode=param_opcode,.flags=1};
    if (!rpc(&c,0,NULL,GPUD_GPU_INVALID)) return false;
    c=(struct gpud_gpu_call){.opcode=param_opcode}; c.args.param.pad=1;
    if (!rpc(&c,0,NULL,GPUD_GPU_INVALID)) return false;
    c=(struct gpud_gpu_call){.opcode=GPUD_GPU_WAIT_BO}; c.args.wait.handle=0xdeadbeefU;
    if (!rpc(&c,0,NULL,GPUD_GPU_NOENT)) return false;
    if (backend_driver==GPUD_GPU_DRIVER_PANFROST) {
        c=(struct gpud_gpu_call){.opcode=GPUD_GPU_PANFROST_SUBMIT,.bo_count=1,.bos={0xdeadbeefU}};
        c.args.panfrost_submit=(struct gpud_gpu_panfrost_submit){.jc=0x2000000,.bo_handle_count=1};
        if (!rpc(&c,0,NULL,GPUD_GPU_NOENT)) return false;
        c.args.panfrost_submit.jc++;
        return rpc(&c,0,NULL,GPUD_GPU_INVALID) && panfrost_job(0);
    }
    c=(struct gpud_gpu_call){.opcode=GPUD_GPU_SUBMIT_CL}; c.args.cl.in_sync_bcl=1;
    if (!rpc(&c,0,NULL,GPUD_GPU_NOTSUP)) return false;
    c=(struct gpud_gpu_call){.opcode=GPUD_GPU_SUBMIT_TFU}; c.args.tfu.in_sync=1;
    if (!rpc(&c,0,NULL,GPUD_GPU_NOTSUP)) return false;
    c=(struct gpud_gpu_call){.opcode=GPUD_GPU_SUBMIT_CSD}; c.args.csd.in_sync=1;
    if (!rpc(&c,0,NULL,GPUD_GPU_NOTSUP)) return false;
    struct gpud_gpu_extension sync={.id=GPUD_GPU_EXT_MULTI_SYNC};
    cpu_init(&c,GPUD_GPU_EXT_MULTI_SYNC,&sync,sizeof(sync),NULL,0);
    if (!rpc(&c,0,NULL,GPUD_GPU_NOTSUP)) return false;
    struct bo b={0}; bool valid=false;
    if (!bo_new(4096,&b)) goto out;
    struct gpud_gpu_result_data r;
    c=(struct gpud_gpu_call){.opcode=GPUD_GPU_IMPORT_SURFACE};
    if (!rpc(&c,b.port,&r,0) || !check("repeat import",r.handle==b.handle && r.address==b.offset && r.length==b.size,
        "handle=%u expected=%u address=%#llx expected=%#x bytes=%llu expected=%u",r.handle,b.handle,(unsigned long long)r.address,b.offset,(unsigned long long)r.length,b.size)) goto out;
    c=(struct gpud_gpu_call){.opcode=GPUD_GPU_SUBMIT_CL,.bo_count=1,.bos={b.handle}};
    c.args.cl=(struct gpud_gpu_submit_cl){.bo_handle_count=1,.rcl_start=b.offset+b.size,.rcl_end=b.offset+b.size+4,.qma=b.offset,.qms=b.size,.qts=b.offset};
    if (!rpc(&c,0,NULL,GPUD_GPU_INVALID)) goto out;
    struct gpud_gpu_timestamp_query t={.count=1}; uint32_t bad_offset=b.size-4,query=0;
    c=(struct gpud_gpu_call){.opcode=GPUD_GPU_QUERY_CREATE};
    if (!rpc(&c,0,&r,0)) goto out;
    query=r.handle;
    cpu_init(&c,GPUD_GPU_EXT_TIMESTAMP,&t,sizeof(t),&b.handle,1);
    struct gpud_gpu_timestamp_query *ext=(void *)(c.blob+c.args.cpu.extensions);
    ext->offsets=append(&c,&bad_offset,4); ext->syncs=append(&c,&query,4);
    bool refused=rpc(&c,0,NULL,GPUD_GPU_INVALID);
    bool released=simple(GPUD_GPU_QUERY_DESTROY,query);
    if (!refused || !released) goto out;
    c=(struct gpud_gpu_call){.opcode=GPUD_GPU_SUBMIT_CPU,.bo_count=1,.bos={b.handle},.blob_size=8};
    c.args.cpu=(struct gpud_gpu_submit_cpu){.bo_handle_count=1,.flags=GPUD_GPU_SUBMIT_EXTENSION,.extensions=UINT64_MAX-7};
    if (!rpc(&c,0,NULL,GPUD_GPU_INVALID)) goto out;
    c.args.cpu.extensions=8;
    if (!rpc(&c,0,NULL,GPUD_GPU_INVALID)) goto out;
    c=(struct gpud_gpu_call){.opcode=GPUD_GPU_PERFMON_CREATE}; c.args.perfmon_create.ncounters=1;
    if (!rpc(&c,0,&r,0)) goto out;
    uint32_t mon=r.args.perfmon_create.id;
    c=(struct gpud_gpu_call){.opcode=GPUD_GPU_PERFMON_SET_GLOBAL}; c.args.perfmon_global.id=mon;
    bool global=rpc(&c,0,NULL,0);
    if (global) {
        valid=rpc(&c,0,NULL,GPUD_GPU_BUSY);
        c.args.perfmon_global.flags=GPUD_GPU_PERFMON_CLEAR_GLOBAL;
        valid=rpc(&c,0,NULL,0) && valid;
    }
    valid=simple(GPUD_GPU_PERFMON_DESTROY,mon) && global && valid;
out:
    bo_free(&b); return valid;
}
static bool retired(const struct gpud_gpu_stats *s)
{
    if (baseline.sessions) return s->sessions==baseline.sessions;
    return !s->sessions && s->bos==baseline.bos && !s->jobs && s->ptes==baseline.ptes &&
        s->buffers==baseline.buffers && s->imports==baseline.imports && s->bytes==baseline.bytes && s->timeline_refs==baseline.timeline_refs;
}
static bool idle(bool require_idle_power)
{
    struct gpud_gpu_stats s={0}; uint64_t deadline=now_ns()+15000000000ULL;
    unsigned int expected=GPUD_GPU_POWER_UNKNOWN;
    bool shared=baseline.sessions!=0;
    do {
        if (!get_stats(&s)) return false;
        expected=(backend_driver!=GPUD_GPU_DRIVER_PANFROST && (stay_powered<0?s.soc==2712:stay_powered))?GPUD_GPU_POWER_ON:GPUD_GPU_POWER_OFF;
        if (retired(&s) && (!require_idle_power || shared || s.power_state==expected)) break;
        usleep(10000);
    } while (now_ns()<deadline);
    print_stats("idle",&s);
    bool empty=shared?check("retired sessions",retired(&s),
        "sessions=%llu expected=%llu; other clients own bos=%llu jobs=%llu ptes=%llu buffers=%llu imports=%llu bytes=%llu timeline_refs=%llu",
        (unsigned long long)s.sessions,(unsigned long long)baseline.sessions,(unsigned long long)s.bos,(unsigned long long)s.jobs,(unsigned long long)s.ptes,
        (unsigned long long)s.buffers,(unsigned long long)s.imports,(unsigned long long)s.bytes,(unsigned long long)s.timeline_refs):
        check("retired resources",retired(&s),
        "sessions=%llu bos=%llu jobs=%llu ptes=%llu buffers=%llu imports=%llu bytes=%llu timeline_refs=%llu expected=0,%llu,0,%llu,%llu,%llu,%llu,%llu",
        (unsigned long long)s.sessions,(unsigned long long)s.bos,(unsigned long long)s.jobs,(unsigned long long)s.ptes,(unsigned long long)s.buffers,(unsigned long long)s.imports,(unsigned long long)s.bytes,(unsigned long long)s.timeline_refs,
        (unsigned long long)baseline.bos,(unsigned long long)baseline.ptes,(unsigned long long)baseline.buffers,
        (unsigned long long)baseline.imports,(unsigned long long)baseline.bytes,(unsigned long long)baseline.timeline_refs);
    bool power=require_idle_power?shared?s.power_state<=1:s.power_state==expected:s.power_state<=1;
    return check(require_idle_power?"idle power":"initial power query",power,
        "soc=%u power=%u expected=%s",s.soc,s.power_state,require_idle_power && !shared?(expected==GPUD_GPU_POWER_ON?"1":"0"):"0|1") && empty;
}
static bool tfu_sample(struct bo *source,uint32_t offset,uint32_t key)
{
    if (backend_driver==GPUD_GPU_DRIVER_PANFROST) return panfrost_sample(source,offset,(offset/4)^key,(offset/4+1)^key,(offset/4+2)^key);
    struct bo destination={0}; bool valid=false;
    if (!bo_new(4096,&destination)) goto out;
    memset(destination.map,0xa5,destination.size);
    if (!bo_unlock(&destination)) goto out;
    struct gpud_gpu_call c={.opcode=GPUD_GPU_SUBMIT_TFU};
    c.args.tfu.bo_handles[0]=destination.handle; c.args.tfu.bo_handles[1]=source->handle;
    if (!check("TFU sample range",offset<=source->size && 4096<=source->size-offset && !(offset&4095),
        "offset=%u bytes=4096 source_bytes=%u expected aligned 4096 and inside source",offset,source->size)) goto out;
    if (!check("TFU sample arguments",tfu_args(&c.args.tfu,source->offset+offset,destination.offset,64,16),"width=64 height=16 version=%d expected=42|71",v3d_ver)) goto out;
    struct gpud_gpu_result_data reply;
    if (!submit(&c,&reply) || !complete(reply.job,c.cookie,false) || !bo_lock(&destination)) goto out;
    const volatile uint32_t *pixels=(const volatile uint32_t *)destination.map;
    unsigned int bad=0;
    for (unsigned int i=0;i<1024;i++) {
        unsigned int where=tfu_out_word(i,64,16);
        uint32_t wanted=(offset/4+i)^key;
        if (pixels[where]!=wanted && bad++<4) check("GPU stress readback",false,"source_handle=%u source_offset=%u image_word=%u output_word=%u value=%#x expected=%#x",source->handle,offset,i,where,pixels[where],wanted);
    }
    valid=check("GPU stress page",!bad,"source_handle=%u source_offset=%u wrong_words=%u expected=0",source->handle,offset,bad) &&
        check("GPU stress guard",pixels[1024]==0xa5a5a5a5U,"value=%#x expected=%#x",pixels[1024],0xa5a5a5a5U);
out:
    bo_free(&destination); return valid;
}
static bool churn(unsigned int rounds)
{
    const unsigned int sizes[]={4096,16384,65536,1U<<20,2U<<20,3U<<20,16U<<20};
    for (unsigned int round=0;round<rounds;round++) {
        struct bo bos[7]={0}; bool valid=false;
        for (unsigned int i=0;i<7;i++) if (!bo_new(sizes[i],&bos[i])) goto out;
        for (unsigned int i=0;i<7;i++) {
            struct bo *b=&bos[i]; volatile uint32_t *p=(volatile uint32_t *)b->map;
            uint32_t key=0xa5000000U|((uint32_t)getpid()&0xfff)<<12|(round&0x1ff)<<3|i;
            for (unsigned int j=0;j<b->size/4;j++) if (p[j]) { check("BO zero fill",false,"round=%u BO=%u word=%u value=%#x expected=0",round,i,j,p[j]); goto out; }
            for (unsigned int j=0;j<b->size/4;j++) p[j]=j^key;
            if (!bo_unlock(b)) goto out;
        }
        usleep(20000);
        for (unsigned int i=0;i<7;i++) {
            struct bo *b=&bos[i];
            if (!bo_lock(b)) goto out;
            const volatile uint32_t *p=(const volatile uint32_t *)b->map;
            uint32_t key=0xa5000000U|((uint32_t)getpid()&0xfff)<<12|(round&0x1ff)<<3|i;
            unsigned int bad=0;
            for (unsigned int j=0;j<b->size/4;j++) if (p[j]!=(j^key)) {
                if (bad++<4) check("BO pattern",false,"round=%u BO=%u word=%u value=%#x expected=%#x",round,i,j,p[j],j^key);
            }
            if (!check("BO readback",!bad,"round=%u BO=%u bytes=%u wrong_words=%u expected=0",round,i,b->size,bad)) goto out;
            if (!bo_unlock(b) || !tfu_sample(b,0,key) || !tfu_sample(b,b->size-4096,key)) goto out;
        }
        valid=true;
out:
        for (unsigned int i=0;i<7;i++) bo_free(&bos[i]);
        if (!valid) return false;
    }
    return true;
}
struct child { pid_t pid; int ready,go; };
static bool make_pipe(int fds[2])
{
    int original[2];
    int error=pipe(original);
    if (!check("pipe",!error,"result=%d expected=0 errno=%d",error,errno)) return false;
    fds[0]=fcntl(original[0],F_DUPFD_CLOEXEC,10); fds[1]=fcntl(original[1],F_DUPFD_CLOEXEC,10);
    close(original[0]); close(original[1]);
    if (!check("pipe descriptors",fds[0]>=10 && fds[1]>=10,"fds=%d,%d expected >=10 errno=%d",fds[0],fds[1],errno)) {
        if (fds[0]>=0) close(fds[0]); if (fds[1]>=0) close(fds[1]); return false;
    }
    return true;
}
static bool spawn(const char *self,const char *mode,unsigned int rounds,struct child *child)
{
    int ready[2],go[2];
    if (!make_pipe(ready)) return false;
    if (!make_pipe(go)) { close(ready[0]); close(ready[1]); return false; }
    posix_spawn_file_actions_t actions;
    int error=posix_spawn_file_actions_init(&actions);
    bool initialized=!error;
    if (!error) error=posix_spawn_file_actions_adddup2(&actions,ready[1],3);
    if (!error) error=posix_spawn_file_actions_adddup2(&actions,go[0],4);
    char count[24]; snprintf(count,sizeof(count),"%u",rounds);
    char *args[]={(char *)self,(char *)mode,count,NULL};
    if (!error) error=posix_spawnp(&child->pid,self,&actions,NULL,args,environ);
    if (initialized) posix_spawn_file_actions_destroy(&actions);
    close(ready[1]); close(go[0]);
    if (!check("spawn",!error,"mode=%s result=%d expected=0",mode,error)) { close(ready[0]); close(go[1]); return false; }
    child->ready=ready[0]; child->go=go[1]; return true;
}
static bool ready(struct child *child)
{
    struct pollfd fd={.fd=child->ready,.events=POLLIN}; int result;
    do { result=poll(&fd,1,30000); } while (result<0 && errno==EINTR);
    if (!check("child ready poll",result==1,"pid=%d result=%d expected=1 events=%#x expected readable errno=%d",child->pid,result,fd.revents,errno)) return false;
    char value=0; ssize_t n=read(child->ready,&value,1);
    close(child->ready); child->ready=-1;
    return check("child ready",n==1 && value=='R',"pid=%d bytes=%ld expected=1 value=%u expected=%u",child->pid,(long)n,(unsigned char)value,'R');
}
static bool start(struct child *child)
{
    char value='G'; ssize_t n=write(child->go,&value,1);
    close(child->go); child->go=-1;
    return check("child start",n==1,"pid=%d bytes=%ld expected=1 errno=%d",child->pid,(long)n,errno);
}
static bool join(struct child *child,bool killed)
{
    int status=0; pid_t result;
    do { result=waitpid(child->pid,&status,0); } while (result<0 && errno==EINTR);
    if (child->ready>=0) close(child->ready); if (child->go>=0) close(child->go);
    return check("child exit",result==child->pid && (killed?(WIFSIGNALED(status) && WTERMSIG(status)==SIGKILL):(WIFEXITED(status) && WEXITSTATUS(status)==0)),
        "pid=%d waited=%d expected=%d status=%#x exit=%d expected=%d signal=%d expected=%d",child->pid,result,child->pid,status,WIFEXITED(status)?WEXITSTATUS(status):-1,killed?-1:0,WIFSIGNALED(status)?WTERMSIG(status):0,killed?SIGKILL:0);
}
static bool parallel_jobs(const char *self,unsigned int rounds,unsigned int parallel,bool fenced,bool buffers)
{
    struct child children[GPUD_GPU_MAX_SESSIONS]; unsigned int count=0; bool valid=false;
    for (;count<parallel;count++) {
        printf("gputest: spawning worker=%u of=%u rounds=%u\n",count+1,parallel,rounds);
        if (!spawn(self,buffers?"_bo_worker":fenced?"_fence_worker":"_worker",rounds,&children[count])) goto stop;
    }
    for (unsigned int i=0;i<count;i++) if (!ready(&children[i])) goto stop;
    struct gpud_gpu_stats s;
    if (!get_stats(&s)) goto stop;
    print_stats("parallel barrier",&s);
    if (!check("parallel sessions",s.sessions==parallel+baseline.sessions && s.power_state==1,"sessions=%llu expected=%llu power=%u expected=1",(unsigned long long)s.sessions,(unsigned long long)(parallel+baseline.sessions),s.power_state)) goto stop;
    valid=true;
stop:
    for (unsigned int i=0;i<count;i++) if (valid) { if (!start(&children[i])) valid=false; } else kill(children[i].pid,SIGKILL);
    bool aborting=!valid;
    if (aborting) for (unsigned int i=0;i<count;i++) kill(children[i].pid,SIGKILL);
    for (unsigned int i=0;i<count;i++) if (!join(&children[i],aborting)) valid=false;
    return idle(true) && valid;
}
static bool killmid(const char *self)
{
    struct child child; bool valid=spawn(self,"_kill",1,&child);
    if (!valid) return false;
    valid=start(&child) && ready(&child);
    struct gpud_gpu_stats s;
    if (valid) valid=get_stats(&s);
    if (valid) {
        print_stats("before client kill",&s);
        unsigned int minimum=backend_driver==GPUD_GPU_DRIVER_PANFROST?2:6;
        valid=check("in-flight kill",s.sessions==1+baseline.sessions && s.jobs>=1 && s.imports>=minimum+baseline.imports,"sessions=%llu expected=%llu jobs=%llu expected>=1 imports=%llu expected>=%llu",(unsigned long long)s.sessions,(unsigned long long)(1+baseline.sessions),(unsigned long long)s.jobs,(unsigned long long)s.imports,(unsigned long long)(minimum+baseline.imports));
    }
    int error=kill(child.pid,SIGKILL);
    valid=check("kill client",!error,"pid=%d result=%d expected=0 errno=%d",child.pid,error,errno) && valid;
    valid=join(&child,true) && valid;
    return idle(true) && valid;
}
static bool worker_gate(bool send_ready)
{
    if (send_ready) {
        char value='R'; ssize_t n=write(3,&value,1); close(3);
        if (!check("worker ready",n==1,"bytes=%ld expected=1 errno=%d",(long)n,errno)) return false;
    }
    char value=0; ssize_t n=read(4,&value,1); close(4);
    return check("worker start",n==1 && value=='G',"bytes=%ld expected=1 value=%u expected=%u",(long)n,(unsigned char)value,'G');
}
static bool probe_session(void)
{
    struct bo b={0},extra={0};
    struct gpud_gpu_memory_limits limits;
    bool valid=bo_new(16384,&b) && bo_unlock(&b) && worker_gate(true) &&
        wait_bo(b.handle,1000000000,0) && get_limits(&limits);
    if (valid && limits.live_objects<limits.max_shared_objects && limits.available_bytes>=16384)
        valid=bo_new(16384,&extra);
    bo_free(&extra); bo_free(&b);
    return valid;
}
static bool fill_session(unsigned int *held,bool alone)
{
    struct gpud_gpu_memory_limits before,after;
    if (!get_limits(&before)) return false;
    struct gpud_gpu_call call={.opcode=GPUD_GPU_IMPORT_SURFACE};
    struct gpud_gpu_result_data reply;
    if (alone && backend_driver==GPUD_GPU_DRIVER_PANFROST) {
        struct gpud_gpu_call hello={.opcode=GPUD_GPU_HELLO};
        if (!rpc(&hello,0,&reply,0)) return false;
        if (reply.capabilities&GPUD_GPU_CAP_PRIVATE_HEAPS) {
            call.opcode=GPUD_GPU_PANFROST_CREATE_HEAP;
            call.args.heap.virtual_size=2ULL<<20;
            call.args.heap.flags=GPUD_GPU_HEAP_NOEXEC|GPUD_GPU_HEAP_ALLOC_ON_FAULT;
        }
    }
    bool heap=call.opcode==GPUD_GPU_PANFROST_CREATE_HEAP;
    unsigned int count=*held;
    for (;count<=before.max_bos;count++) {
        struct bo b={0};
        bool valid=(heap || bo_surface(16384,&b)) && rpc_exchange(&call,b.port,NULL,NULL,&reply);
        bo_free(&b);
        if (!valid) return false;
        if (reply.result || count==before.max_bos) break;
        if (!check("buffer allocation",reply.handle && (heap || reply.length==16384),
            "index=%u opcode=%u handle=%u bytes=%llu",count,call.opcode,reply.handle,(unsigned long long)reply.length)) return false;
    }
    if (!check("buffer refusal",count && reply.result==GPUD_GPU_NOSPC && !reply.handle,
        "buffers=%u maximum=%u result=%u expected=%u handle=%u expected=0",count,before.max_bos,reply.result,GPUD_GPU_NOSPC,reply.handle) ||
        !get_limits(&after)) return false;
    printf("gputest: %s %s buffers=%u maximum=%u result=%u session_bytes=%llu/%llu shared_available=%llu objects=%u/%u\n",
        alone?"solo":"peer",heap?"heap":"import",count,before.max_bos,reply.result,
        (unsigned long long)after.session_used_bytes,(unsigned long long)after.session_bytes,
        (unsigned long long)after.available_bytes,after.live_objects,after.max_shared_objects);
    if (!check("buffer charges",after.session_used_bytes>=before.session_used_bytes+(count-*held)*16384ULL &&
        after.session_used_bytes<=after.session_bytes,"buffers=%u before=%llu after=%llu",count,
        (unsigned long long)before.session_used_bytes,(unsigned long long)after.session_used_bytes)) return false;
    bool exhausted=after.session_bytes-after.session_used_bytes<16384 ||
        (heap ? after.session_reserved_bytes+call.args.heap.virtual_size>after.session_virtual_bytes :
            after.available_bytes<16384 || after.live_objects==after.max_shared_objects);
    if (!check("session buffer count",count==before.max_bos || exhausted,
        "buffers=%u expected=%u or exhausted budget",count,before.max_bos)) return false;
    if (alone && count<before.max_bos)
        printf("gputest: SKIP session count boundary at %u buffers, memory budget reached first\n",before.max_bos);
    else if (alone)
        printf("gputest: session accepted %u buffers and refused %u, memory budget %s\n",
            count,count+1,exhausted?"also exhausted":"available");
    *held=count;
    return true;
}
static bool buffer_limit(const char *self)
{
    struct child child;
    if (!request_limit() || !spawn(self,"_bo_probe",1,&child)) return false;
    unsigned int held=0;
    bool valid=ready(&child) && fill_session(&held,false);
    valid=start(&child) && valid;
    return join(&child,false) && valid && fill_session(&held,true);
}
static bool rounds(unsigned int count)
{
    if (backend_driver==GPUD_GPU_DRIVER_PANFROST) {
        for (unsigned int i=0;i<count;i++) if (!panfrost_job(i)) return false;
        return panfrost_queued(0) && panfrost_queued(1);
    }
    uint64_t before,after;
    if (!param(GPUD_GPU_PARAM_GLOBAL_RESETS,&before)) return false;
    for (unsigned int i=0;i<count;i++) {
        if (!i) printf("gputest: first CL round pid=%d rounds=%u\n",getpid(),count);
        if (!cl_job(0xff000000U|(i*7919U&0xffffffU),false,-1,0) || !tfu_job(i) || !csd_job() || !cpu_jobs()) return false;
    }
    return param(GPUD_GPU_PARAM_GLOBAL_RESETS,&after) && check("jobs without reset",after==before,"before=%llu after=%llu expected equal",(unsigned long long)before,(unsigned long long)after);
}
static bool reset_test(void)
{
    if (backend_driver==GPUD_GPU_DRIVER_PANFROST) {
        printf("gputest: SKIP reset backend=panfrost reason=no protocol reset operation\n");
        return true;
    }
    uint64_t before,after;
    if (!param(GPUD_GPU_PARAM_GLOBAL_RESETS,&before) || !cl_job(0xff102030U,true,-1,0) || !param(GPUD_GPU_PARAM_GLOBAL_RESETS,&after)) return false;
    if (!check("timeout reset",after>before,"before=%llu after=%llu expected after>before",(unsigned long long)before,(unsigned long long)after)) return false;
    return rounds(1);
}
static bool require_fences(void)
{
    struct gpud_gpu_call call={.opcode=GPUD_GPU_HELLO}; struct gpud_gpu_result_data reply;
    return rpc(&call,0,&reply,0) && check("timeline capability",reply.capabilities&GPUD_GPU_CAP_TIMELINES,
        "capabilities=%#llx required=%#llx",(unsigned long long)reply.capabilities,GPUD_GPU_CAP_TIMELINES);
}
static bool fence_stress_prepare(void)
{
    if (!require_fences()) return false;
    fence_input=IOSurfaceTimelineCreate(0); fence_output=IOSurfaceTimelineCreate(0);
    if (!check("stress timelines created",fence_input && fence_output,"input=%p output=%p expected non-NULL",fence_input,fence_output)) return false;
    fence_ports[0]=IOSurfaceTimelineCreateMachPort(fence_input); fence_ports[1]=IOSurfaceTimelineCreateMachPort(fence_output);
    if (!check("stress timeline rights",MACH_PORT_VALID(fence_ports[0]) && MACH_PORT_VALID(fence_ports[1]),"ports=%u,%u expected valid",fence_ports[0],fence_ports[1])) return false;
    fence_submission=true; fence_hold=false; fence_sequence=0;
    return true;
}
static bool fence_worker_prepare(unsigned int role)
{
    if (!require_fences()) return false;
    int error=fence_exchange_join(getenv("GPUD_FENCE_TEST_SERVICE"),role,fence_ports);
    if (!check("fence rights received",!error,"role=%u result=%#x expected=0",role,error)) return false;
    if (role==2) {
        mach_port_t gate=fence_ports[0]; fence_ports[0]=fence_ports[1]; fence_ports[1]=fence_ports[2]; fence_ports[2]=gate;
    }
    const char *abort_mode=getenv("GPUD_FENCE_TEST_ABORT");
    fence_abort=abort_mode && !strcmp(abort_mode,"1");
    fence_input=IOSurfaceTimelineLookupFromMachPort(fence_ports[0]);
    fence_output=IOSurfaceTimelineLookupFromMachPort(fence_ports[1]);
    if (!check("shared timeline lookup",fence_input && fence_output,"input=%p output=%p expected non-NULL",fence_input,fence_output)) return false;
    if (role==3) {
        fence_surface=fence_ports[3];
        if (!check("display producer surface",MACH_PORT_VALID(fence_surface),"port=%u expected valid",fence_surface)) return false;
    }
    fence_submission=true; fence_hold=true; fence_sequence=0;
    return true;
}
static bool fence_chain(const char *self,bool killed,bool aborted)
{
    if (!require_fences()) return false;
    struct fence_exchange exchange={0};
    IOSurfaceTimelineRef timelines[3]={0}; mach_port_t ports[FENCE_TEST_PORTS]={0};
    struct child children[2]={{.ready=-1,.go=-1},{.ready=-1,.go=-1}};
    unsigned int count=killed?1:2,spawned=0;
    bool valid=false;
    int error=fence_exchange_open(&exchange);
    if (!check("fence rendezvous",!error,"result=%#x expected=0",error)) goto out;
    if (!check("fence child environment",!setenv("GPUD_FENCE_TEST_SERVICE",exchange.name,1) &&
        (!aborted || !setenv("GPUD_FENCE_TEST_ABORT","1",1)),"errno=%d expected=0",errno)) goto out;
    for (unsigned int i=0;i<3;i++) {
        timelines[i]=IOSurfaceTimelineCreate(0);
        if (!check("chain timeline",timelines[i]!=NULL,"index=%u expected timeline",i)) goto out;
        ports[i]=IOSurfaceTimelineCreateMachPort(timelines[i]);
        if (!check("chain timeline port",MACH_PORT_VALID(ports[i]),"index=%u port=%u expected valid",i,ports[i])) goto out;
    }
    if (!check("external input promise",!IOSurfaceTimelineAddPending(timelines[0],1),"expected pending value=1")) goto out;
    for (unsigned int i=0;i<count;i++) {
        if (!spawn(self,"_fence",i+1,&children[i])) goto out;
        spawned++;
        error=fence_exchange_accept(&exchange,i+1,ports);
        if (!check("chain rights transferred",!error,"role=%u result=%#x expected=0",i+1,error) || !ready(&children[i])) goto out;
        if (!check("child output is promised",IOSurfaceTimelineGetPendingValue(timelines[i+1])==1,"role=%u pending=%llu expected=1",i+1,(unsigned long long)IOSurfaceTimelineGetPendingValue(timelines[i+1]))) goto out;
    }
    struct gpud_gpu_stats stats;
    if (!get_stats(&stats)) goto out;
    print_stats("fence barrier",&stats);
    if (!check("fence barrier has pending jobs",stats.jobs>=count && stats.sessions==count+1+baseline.sessions,"jobs=%llu minimum=%u sessions=%llu expected=%llu",(unsigned long long)stats.jobs,count,(unsigned long long)stats.sessions,(unsigned long long)(count+1+baseline.sessions))) goto out;
    if (!check("blocked outputs remain unreached",!IOSurfaceTimelineGetValue(timelines[1]) && !IOSurfaceTimelineGetValue(timelines[2]),"first=%llu second=%llu expected=0,0",(unsigned long long)IOSurfaceTimelineGetValue(timelines[1]),(unsigned long long)IOSurfaceTimelineGetValue(timelines[2])) || !tfu_job(777)) goto out;
    if (killed) {
        if (!check("kill fence client",!kill(children[0].pid,SIGKILL),"pid=%d errno=%d expected success",children[0].pid,errno)) goto out;
        bool joined=join(&children[0],true); children[0].pid=0;
        if (!joined) goto out;
        error=IOSurfaceTimelineWait(timelines[1],1,0,10000000000ULL);
        valid=check("dead client output fails",error==kIOReturnAborted,"result=%#x expected=%#x reached=%llu expected=1",error,kIOReturnAborted,(unsigned long long)IOSurfaceTimelineGetValue(timelines[1])) &&
            check("death does not signal the input",IOSurfaceTimelineGetValue(timelines[0])==0,"input=%llu expected=0",(unsigned long long)IOSurfaceTimelineGetValue(timelines[0]));
    } else {
        error=aborted?IOSurfaceTimelineFail(timelines[0],1):IOSurfaceTimelineSignal(timelines[0],1);
        if (!check(aborted?"fail chain gate":"release chain gate",!error,"result=%#x expected success",error)) goto out;
        for (unsigned int i=0;i<count;i++) if (!start(&children[i])) goto out;
        error=IOSurfaceTimelineWait(timelines[2],1,0,10000000000ULL);
        if (!check(aborted?"chain fails final point":"chain reaches final point",error==(aborted?kIOReturnAborted:KERN_SUCCESS),
            "result=%#x reached=%llu expected=1",error,(unsigned long long)IOSurfaceTimelineGetValue(timelines[2]))) goto out;
        valid=true;
        for (unsigned int i=0;i<count;i++) { bool joined=join(&children[i],false); children[i].pid=0; valid=joined && valid; }
    }
out:
    for (unsigned int i=0;i<spawned;i++) if (children[i].pid>0) { kill(children[i].pid,SIGKILL); join(&children[i],true); }
    for (unsigned int i=0;i<3;i++) {
        if (MACH_PORT_VALID(ports[i])) mach_port_deallocate(mach_task_self(),ports[i]);
        if (timelines[i]) CFRelease(timelines[i]);
    }
    unsetenv("GPUD_FENCE_TEST_SERVICE"); unsetenv("GPUD_FENCE_TEST_ABORT");
    fence_exchange_close(&exchange);
    return valid;
}
static bool backend_info(void)
{
    struct gpud_gpu_call call={.opcode=GPUD_GPU_HELLO};
    struct gpud_gpu_result_data hello={0},reply={0};
    if (!rpc(&call,0,&hello,0)) return false;
    call.opcode=GPUD_GPU_GET_BACKEND;
    if (!rpc(&call,0,&reply,0)) return false;
    struct gpud_gpu_backend_info *info=&reply.args.backend;
    if (!check("backend metadata",info->driver<=GPUD_GPU_DRIVER_PANFROST && !info->flags &&
        memchr(info->name,0,sizeof(info->name)),"driver=%u flags=%llu",info->driver,(unsigned long long)info->flags)) return false;
    backend_driver=info->driver;
    printf("GPU backend=%s driver=%u version=%u.%u.%u capabilities=%#llx available=%u\n",info->name,
        info->driver,info->major,info->minor,info->patch,(unsigned long long)hello.capabilities,
        !!(hello.capabilities&GPUD_GPU_CAP_AVAILABLE));
    if (!check("memory limits capability",hello.capabilities&GPUD_GPU_CAP_MEMORY_LIMITS,
        "capabilities=%#llx required=%#llx",(unsigned long long)hello.capabilities,(unsigned long long)GPUD_GPU_CAP_MEMORY_LIMITS)) return false;
    struct gpud_gpu_memory_limits *limits=&reply.args.memory_limits;
    if (!get_limits(limits)) return false;
    if (!check("memory limits policy",limits->version==GPUD_GPU_MEMORY_LIMITS_VERSION && limits->size==sizeof(*limits) &&
        !limits->reserved && limits->client_class<=GPUD_GPU_CLASS_BACKGROUND &&
        limits->allocation_bytes<=limits->session_bytes && limits->session_bytes<=limits->shared_connection_bytes &&
        limits->available_bytes<=limits->shared_connection_bytes && limits->device_used_bytes==limits->shared_connection_bytes-limits->available_bytes,
        "version=%u size=%u allocation=%llu session=%llu available=%llu used=%llu",limits->version,limits->size,
        (unsigned long long)limits->allocation_bytes,(unsigned long long)limits->session_bytes,
        (unsigned long long)limits->available_bytes,(unsigned long long)limits->device_used_bytes)) return false;
    allocation_limit=limits->allocation_bytes;
    printf("GPU memory limits version=%u size=%u session=%llu allocation=%llu shared=%llu virtual=%llu bos=%u jobs=%u sessions=%u shared_objects=%u request_bos=%u\n",
        limits->version,limits->size,(unsigned long long)limits->session_bytes,(unsigned long long)limits->allocation_bytes,
        (unsigned long long)limits->shared_connection_bytes,(unsigned long long)limits->session_virtual_bytes,
        limits->max_bos,limits->max_jobs,limits->max_sessions,limits->max_shared_objects,GPUD_GPU_MAX_BOS);
    return true;
}
int main(int argc,char **argv)
{
    setvbuf(stdout,NULL,_IOLBF,0);
    signal(SIGPIPE,SIG_IGN);
    const char *policy=getenv("GPUD_V3D_STAY_POWERED");
    if (policy && strcmp(policy,"0") && strcmp(policy,"1")) {
        fprintf(stderr,"gputest: GPUD_V3D_STAY_POWERED=%s expected unset|0|1\n",policy);
        return 64;
    }
    stay_powered=policy ? !strcmp(policy,"1") : -1;
    if (argc<2) goto usage;
    unsigned long count=argc>2?strtoul(argv[2],NULL,10):1,parallel=argc>3?strtoul(argv[3],NULL,10):1;
    if (!count || count>100000 || !parallel || parallel>GPUD_GPU_MAX_SESSIONS) goto usage;
    bool fence_stress=!strcmp(argv[1],"fencestress"),fenced_worker=!strcmp(argv[1],"_fence_worker");
    bool fences=!strcmp(argv[1],"fences"),fence_killed=!strcmp(argv[1],"fencekill"),fence_aborted=!strcmp(argv[1],"fenceabort"),timeline_worker=!strcmp(argv[1],"_fence");
    bool jobs=!strcmp(argv[1],"jobs") || fence_stress,stress=!strcmp(argv[1],"bostress"),killed=!strcmp(argv[1],"killmid"),reset=!strcmp(argv[1],"reset");
    bool buffer_worker=!strcmp(argv[1],"_bo_worker"),probe=!strcmp(argv[1],"_bo_probe"),limit=!strcmp(argv[1],"bolimit");
    bool worker=!strcmp(argv[1],"_worker") || fenced_worker || buffer_worker || probe,kill_worker=!strcmp(argv[1],"_kill"),protocol=!strcmp(argv[1],"protocol"),status=!strcmp(argv[1],"stats");
    bool unavailable=!strcmp(argv[1],"unavailable"),denied=!strcmp(argv[1],"denied"),internal=worker || kill_worker || timeline_worker;
    bool info=!strcmp(argv[1],"info");
    if ((!jobs && !stress && !limit && !killed && !reset && !internal && !protocol && !status && !unavailable && !denied && !fences && !fence_killed && !fence_aborted && !info) ||
        (jobs?argc!=4:stress||internal?argc!=3:argc!=2) || (timeline_worker && count>3)) goto usage;
    bool valid=connect_service();
    if (valid && !info && !status && !unavailable && !denied) valid=backend_info();
    struct gpud_gpu_stats before={0},after={0};
    if (valid && !internal && !status && !denied && !info) {
        valid=get_stats(&before);
        if (valid) {
            baseline=before; baseline.jobs=0;
            if (baseline.sessions) print_stats("baseline with running clients",&before);
        }
    }
    if (valid && !internal && !status && !unavailable && !denied && !info) valid=idle(false) && get_stats(&before);
    if (valid) {
        if (info) valid=backend_info();
        else if (denied) valid=admission_denied();
        else if (unavailable) valid=unavailable_backend();
        else if (jobs) valid=parallel_jobs(argv[0],(unsigned int)count,(unsigned int)parallel,fence_stress,false);
        else if (stress && backend_driver==GPUD_GPU_DRIVER_PANFROST) valid=parallel_jobs(argv[0],(unsigned int)count,2,false,true);
        else if (killed) valid=killmid(argv[0]);
        else if (status) { valid=get_stats(&after); if (valid) print_stats("stats",&after); }
        else {
            valid=open_session();
            if (valid && fenced_worker) valid=fence_stress_prepare() && worker_gate(true) && rounds((unsigned int)count);
            else if (valid && buffer_worker) valid=worker_gate(true) && churn((unsigned int)count);
            else if (valid && probe) valid=probe_session();
            else if (valid && worker) valid=worker_gate(true) && rounds((unsigned int)count);
            else if (valid && timeline_worker) valid=fence_worker_prepare((unsigned int)count) && tfu_job((unsigned int)count);
            else if (valid && (fences || fence_killed || fence_aborted)) valid=fence_chain(argv[0],fence_killed,fence_aborted);
            else if (valid && kill_worker) valid=worker_gate(false) && (backend_driver==GPUD_GPU_DRIVER_PANFROST?panfrost_queued(2):cl_job(0xff556677U,true,3,0));
            else if (valid && stress) valid=churn((unsigned int)count);
            else if (valid && limit) valid=buffer_limit(argv[0]);
            else if (valid && reset) valid=reset_test();
            else if (valid && protocol) valid=protocol_checks();
            if (session && transport_ok) { valid=simple(GPUD_GPU_CLOSE,0) && valid; session=0; }
            fence_client_close();
            if (!internal) valid=idle(true) && valid;
        }
    }
    if (!internal && !status && !unavailable && !denied && !info && transport_ok) {
        bool measured=get_stats(&after);
        bool checked=measured && (jobs || stress || limit || protocol || fences || fence_killed || fence_aborted);
        if (checked && baseline.sessions && after.resets!=before.resets)
            printf("gputest: resets before=%llu after=%llu with other clients; this test's jobs checked their own results\n",
                (unsigned long long)before.resets,(unsigned long long)after.resets);
        else if (checked) valid=check("unexpected resets",after.resets==before.resets,"before=%llu after=%llu expected equal",(unsigned long long)before.resets,(unsigned long long)after.resets) && valid;
        valid=measured && valid;
    }
    disconnect_service();
    printf("gputest: %s mode=%s pid=%d checks=%u failures=%u\n",valid && !failures?"PASS":"FAIL",argv[1],getpid(),checks,failures);
    return valid && !failures?0:1;
usage:
    fprintf(stderr,"usage: pie-gpud-gputest jobs N PARALLEL | fencestress N PARALLEL | fences | fencekill | fenceabort | bostress N | bolimit | killmid | reset | protocol | stats | info | unavailable | denied\n");
    return 2;
}
