/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
/* Usage: watch the service port with client_watch_dead and receive with CLIENT_DEATH_RECEIVE. */
/* client_death_notice returns 1 when the watched port died, 2 for another notice, 0 for other */
/* messages and -EPROTO for a malformed notice. */
#ifndef PIE_GPUD_CLIENT_DEATH_H
#define PIE_GPUD_CLIENT_DEATH_H
#include <errno.h>
#include <mach/mach.h>
#include <mach/notify.h>
#include <stddef.h>
#include <string.h>
#define CLIENT_DEATH_RECEIVE (MACH_RCV_MSG|MACH_RCV_TIMEOUT|MACH_RCV_TRAILER_TYPE(MACH_MSG_TRAILER_FORMAT_0)|MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT))
static inline int client_watch_dead(mach_port_t port,mach_port_t receiver)
{
    mach_port_t previous=MACH_PORT_NULL;
    kern_return_t error=mach_port_request_notification(mach_task_self(),port,MACH_NOTIFY_DEAD_NAME,0,
        receiver,MACH_MSG_TYPE_MAKE_SEND_ONCE,&previous);
    if (previous) mach_port_deallocate(mach_task_self(),previous);
    return error?-EIO:0;
}
static inline int client_death_notice(mach_msg_header_t *header,size_t capacity,mach_port_t watched)
{
    if (header->msgh_id!=MACH_NOTIFY_DEAD_NAME && header->msgh_id!=MACH_NOTIFY_SEND_ONCE) return 0;
    size_t size=header->msgh_id==MACH_NOTIFY_DEAD_NAME?offsetof(mach_dead_name_notification_t,trailer):offsetof(mach_send_once_notification_t,trailer);
    size_t offset=(header->msgh_size+3ULL)&~3ULL;
    if ((header->msgh_bits&MACH_MSGH_BITS_COMPLEX) || header->msgh_size!=size ||
        capacity<sizeof(mach_msg_audit_trailer_t) || offset>capacity-sizeof(mach_msg_audit_trailer_t)) return -EPROTO;
    const mach_msg_audit_trailer_t *audit=(const void *)((const unsigned char *)header+offset);
    const audit_token_t zero={0};
    if (audit->msgh_trailer_type!=MACH_MSG_TRAILER_FORMAT_0 || audit->msgh_trailer_size<sizeof(*audit) ||
        memcmp(&audit->msgh_audit,&zero,sizeof(zero))) return -EPROTO;
    if (header->msgh_id==MACH_NOTIFY_SEND_ONCE) return 2;
    mach_port_t dead=((const mach_dead_name_notification_t *)header)->not_port;
    if (!MACH_PORT_VALID(dead)) return -EPROTO;
    mach_port_deallocate(mach_task_self(),dead);
    return dead==watched?1:2;
}
static inline void client_drain_notifications(mach_port_t receiver)
{
    for (;;) {
        union { mach_msg_header_t header; unsigned char bytes[1024]; } message={0};
        if (mach_msg(&message.header,CLIENT_DEATH_RECEIVE,0,sizeof(message),receiver,0,MACH_PORT_NULL)) break;
        client_death_notice(&message.header,sizeof(message),MACH_PORT_NULL);
        mach_msg_destroy(&message.header);
    }
}
#endif
