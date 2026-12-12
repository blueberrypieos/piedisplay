/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
/* Usage: transfer test timeline and surface send rights between test processes. */
#ifndef GPUD_FENCE_IPC_H
#define GPUD_FENCE_IPC_H
#include <mach/mach.h>
#include <servers/bootstrap.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define FENCE_TEST_PORTS 4U
#define FENCE_TEST_JOIN 0x54494d30
#define FENCE_TEST_REPLY 0x54494d31
struct fence_exchange { mach_port_t receive; char name[128]; int registered; };
struct fence_join_message { mach_msg_header_t header; uint32_t role,reserved; };
struct fence_rights_message {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t ports[FENCE_TEST_PORTS];
    uint32_t role;
};
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static inline int fence_register(const char *name,mach_port_t port)
{
    return bootstrap_register(bootstrap_port,(char *)name,port);
}
#pragma clang diagnostic pop
static inline int fence_exchange_open(struct fence_exchange *exchange)
{
    memset(exchange,0,sizeof(*exchange));
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC,&time);
    snprintf(exchange->name,sizeof(exchange->name),"com.blueberrypieos.gputest.%u.%llu",
        (unsigned int)getpid(),(unsigned long long)time.tv_sec*1000000000+(unsigned long long)time.tv_nsec);
    kern_return_t error=mach_port_allocate(mach_task_self(),MACH_PORT_RIGHT_RECEIVE,&exchange->receive);
    if (!error) error=mach_port_insert_right(mach_task_self(),exchange->receive,exchange->receive,MACH_MSG_TYPE_MAKE_SEND);
    if (!error) error=fence_register(exchange->name,exchange->receive);
    exchange->registered=!error;
    return error;
}
static inline void fence_exchange_close(struct fence_exchange *exchange)
{
    if (!MACH_PORT_VALID(exchange->receive)) return;
    if (exchange->registered) fence_register(exchange->name,MACH_PORT_NULL);
    mach_port_mod_refs(mach_task_self(),exchange->receive,MACH_PORT_RIGHT_RECEIVE,-1);
    mach_port_deallocate(mach_task_self(),exchange->receive);
    exchange->receive=MACH_PORT_NULL;
}
static inline int fence_exchange_accept(struct fence_exchange *exchange,unsigned int role,const mach_port_t ports[FENCE_TEST_PORTS])
{
    union { struct fence_join_message message; unsigned char bytes[sizeof(struct fence_join_message)+sizeof(mach_msg_max_trailer_t)]; } incoming={0};
    kern_return_t error=mach_msg(&incoming.message.header,MACH_RCV_MSG|MACH_RCV_TIMEOUT,0,
        sizeof(incoming),exchange->receive,10000,MACH_PORT_NULL);
    if (error) return error;
    struct fence_join_message *message=&incoming.message;
    if ((message->header.msgh_bits&MACH_MSGH_BITS_COMPLEX) || message->header.msgh_id!=FENCE_TEST_JOIN ||
        message->header.msgh_size!=sizeof(*message) || message->role!=role || message->reserved ||
        MACH_MSGH_BITS_REMOTE(message->header.msgh_bits)!=MACH_MSG_TYPE_PORT_SEND_ONCE) {
        mach_msg_destroy(&message->header); return KERN_INVALID_ARGUMENT;
    }
    struct fence_rights_message reply={.header={.msgh_bits=MACH_MSGH_BITS_COMPLEX|MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE,0),
        .msgh_size=sizeof(reply),.msgh_remote_port=message->header.msgh_remote_port,.msgh_id=FENCE_TEST_REPLY},
        .body={.msgh_descriptor_count=FENCE_TEST_PORTS},.role=role};
    message->header.msgh_remote_port=MACH_PORT_NULL;
    for (unsigned int i=0;i<FENCE_TEST_PORTS;i++) reply.ports[i]=(mach_msg_port_descriptor_t){
        .name=ports[i],.type=MACH_MSG_PORT_DESCRIPTOR,.disposition=MACH_MSG_TYPE_COPY_SEND};
    return mach_msg(&reply.header,MACH_SEND_MSG|MACH_SEND_TIMEOUT,sizeof(reply),0,MACH_PORT_NULL,10000,MACH_PORT_NULL);
}
static inline int fence_exchange_join(const char *name,unsigned int role,mach_port_t ports[FENCE_TEST_PORTS])
{
    if (!name || !*name) return KERN_INVALID_ARGUMENT;
    mach_port_t server=MACH_PORT_NULL,receive=MACH_PORT_NULL;
    kern_return_t error=bootstrap_look_up(bootstrap_port,(char *)name,&server);
    if (!error) error=mach_port_allocate(mach_task_self(),MACH_PORT_RIGHT_RECEIVE,&receive);
    union {
        struct fence_join_message request;
        struct fence_rights_message reply;
        unsigned char bytes[sizeof(struct fence_rights_message)+sizeof(mach_msg_max_trailer_t)];
    } message={0};
    if (!error) {
        message.request=(struct fence_join_message){.header={.msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,MACH_MSG_TYPE_MAKE_SEND_ONCE),
            .msgh_size=sizeof(message.request),.msgh_remote_port=server,.msgh_local_port=receive,.msgh_id=FENCE_TEST_JOIN},.role=role};
        error=mach_msg(&message.request.header,MACH_SEND_MSG|MACH_SEND_TIMEOUT|MACH_RCV_MSG|MACH_RCV_TIMEOUT,
            sizeof(message.request),sizeof(message),receive,10000,MACH_PORT_NULL);
        if (!error) {
            int valid=(message.reply.header.msgh_bits&MACH_MSGH_BITS_COMPLEX) && message.reply.header.msgh_id==FENCE_TEST_REPLY &&
                message.reply.header.msgh_size==sizeof(message.reply) && message.reply.body.msgh_descriptor_count==FENCE_TEST_PORTS &&
                message.reply.role==role;
            for (unsigned int i=0;i<FENCE_TEST_PORTS;i++) valid=valid && message.reply.ports[i].type==MACH_MSG_PORT_DESCRIPTOR &&
                (!MACH_PORT_VALID(message.reply.ports[i].name) || message.reply.ports[i].disposition==MACH_MSG_TYPE_PORT_SEND);
            if (valid) for (unsigned int i=0;i<FENCE_TEST_PORTS;i++) {
                ports[i]=message.reply.ports[i].name; message.reply.ports[i].name=MACH_PORT_NULL;
            }
            else error=KERN_INVALID_ARGUMENT;
            mach_msg_destroy(&message.reply.header);
        }
    }
    if (MACH_PORT_VALID(receive)) mach_port_mod_refs(mach_task_self(),receive,MACH_PORT_RIGHT_RECEIVE,-1);
    if (MACH_PORT_VALID(server)) mach_port_deallocate(mach_task_self(),server);
    return error;
}
#endif
