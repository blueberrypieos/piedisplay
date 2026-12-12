/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include <errno.h>
#include <mach/mach.h>
#include <mach/notify.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "gpud_death.h"
#include "gpud_loop.h"
#define DEATH_SLOTS 128U
struct death_entry {
    mach_port_t port, notice;
    unsigned int kind, refs[GPUD_LOOP_COUNT], pending, delivered, retiring;
};
static struct death_entry entries[DEATH_SLOTS];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static mach_port_t port_set, control;
static pthread_t worker;
static unsigned int running, stopping;
static int zero_audit(const audit_token_t *audit)
{
    const audit_token_t zero = {0};
    return !memcmp(audit, &zero, sizeof(zero));
}
static void drop_notice(struct death_entry *entry)
{
    mach_port_mod_refs(mach_task_self(),entry->notice,MACH_PORT_RIGHT_RECEIVE,-1);
    memset(entry,0,sizeof(*entry));
}
static void deliver_notice(mach_port_t notice,unsigned int id,mach_port_t port)
{
    if (id==MACH_NOTIFY_DEAD_NAME && MACH_PORT_VALID(port)) mach_port_deallocate(mach_task_self(),port);
    for (unsigned int i=0;i<DEATH_SLOTS;i++) {
        struct death_entry *entry=&entries[i];
        if (!entry->port || entry->notice!=notice) continue;
        int dead=id==MACH_NOTIFY_DEAD_NAME && entry->kind==GPUD_DEATH_DEAD_NAME && entry->port==port;
        int empty=id==MACH_NOTIFY_NO_SENDERS && entry->kind==GPUD_DEATH_NO_SENDERS;
        int terminal=dead || empty || id==MACH_NOTIFY_SEND_ONCE || (id==MACH_NOTIFY_PORT_DELETED && entry->port==port);
        if (!terminal) break;
        entry->delivered=id;
        if (dead || empty) for (unsigned int loop=0;loop<GPUD_LOOP_COUNT;loop++) if (entry->refs[loop]) {
            entry->pending|=1U<<loop; gpud_loop_wake(loop,GPUD_WAKE_MESSAGE);
        }
        if (entry->retiring) drop_notice(entry);
        break;
    }
}
static void *serve(void *unused)
{
    (void)unused;
    for (;;) {
        union { mach_msg_header_t header; mach_dead_name_notification_t dead;
            mach_no_senders_notification_t empty; unsigned char bytes[512]; } msg = {0};
        kern_return_t result = mach_msg(&msg.header, MACH_RCV_MSG |
            MACH_RCV_TRAILER_TYPE(MACH_MSG_TRAILER_FORMAT_0) | MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT),
            0, sizeof(msg), port_set, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
        if (result) continue;
        pthread_mutex_lock(&lock);
        if (stopping && msg.header.msgh_local_port == control) { pthread_mutex_unlock(&lock); break; }
        size_t offset = ((size_t)msg.header.msgh_size + 3) & ~(size_t)3;
        const mach_msg_audit_trailer_t *audit = (const void *)(msg.bytes + offset);
        int valid = offset <= sizeof(msg) - sizeof(*audit) &&
            audit->msgh_trailer_type == MACH_MSG_TRAILER_FORMAT_0 && audit->msgh_trailer_size >= sizeof(*audit) &&
            zero_audit(&audit->msgh_audit) && !(msg.header.msgh_bits & MACH_MSGH_BITS_COMPLEX);
        if (valid) {
            unsigned int id=(unsigned int)msg.header.msgh_id;
            if ((id==MACH_NOTIFY_DEAD_NAME || id==MACH_NOTIFY_PORT_DELETED) &&
                msg.header.msgh_size==offsetof(mach_dead_name_notification_t,trailer))
                deliver_notice(msg.header.msgh_local_port,id,msg.dead.not_port);
            else if ((id==MACH_NOTIFY_NO_SENDERS && msg.header.msgh_size==offsetof(mach_no_senders_notification_t,trailer)) ||
                (id==MACH_NOTIFY_SEND_ONCE && msg.header.msgh_size==offsetof(mach_send_once_notification_t,trailer)))
                deliver_notice(msg.header.msgh_local_port,id,0);
        }
        pthread_mutex_unlock(&lock);
        mach_msg_destroy(&msg.header);
    }
    return NULL;
}
int gpud_death_start(void)
{
    if (running) return 0;
    kern_return_t error = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_PORT_SET, &port_set);
    if (!error) error = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &control);
    if (!error) error = mach_port_insert_right(mach_task_self(), control, control, MACH_MSG_TYPE_MAKE_SEND);
    if (!error) error = mach_port_move_member(mach_task_self(), control, port_set);
    if (!error) error = pthread_create(&worker, NULL, serve, NULL);
    if (error) { gpud_death_stop(); return -EIO; }
    running = 1; return 0;
}
int gpud_death_watch(unsigned int port, unsigned int kind, unsigned int loop)
{
    if (!running || !MACH_PORT_VALID(port) || loop >= GPUD_LOOP_COUNT ||
        (kind != GPUD_DEATH_DEAD_NAME && kind != GPUD_DEATH_NO_SENDERS)) return -EINVAL;
    pthread_mutex_lock(&lock);
    struct death_entry *entry = NULL;
    for (unsigned int i = 0; i < DEATH_SLOTS; i++) {
        if (entries[i].port == port && entries[i].kind == kind && !entries[i].retiring) { entry = &entries[i]; break; }
        if (!entries[i].port && !entry) entry = &entries[i];
    }
    int error = entry ? 0 : -ENOSPC;
    if (!error && !entry->port) {
        mach_port_t notice = 0, previous = 0;
        kern_return_t result = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &notice);
        if (!result) result = mach_port_move_member(mach_task_self(), notice, port_set);
        if (!result) result = mach_port_request_notification(mach_task_self(), port,
            kind == GPUD_DEATH_DEAD_NAME ? MACH_NOTIFY_DEAD_NAME : MACH_NOTIFY_NO_SENDERS,
            kind == GPUD_DEATH_NO_SENDERS ? 1 : 0, notice, MACH_MSG_TYPE_MAKE_SEND_ONCE, &previous);
        if (previous) mach_port_deallocate(mach_task_self(), previous);
        if (result) { if (notice) mach_port_mod_refs(mach_task_self(), notice, MACH_PORT_RIGHT_RECEIVE, -1); error = -EIO; }
        else *entry = (struct death_entry){.port = port, .notice = notice, .kind = kind};
    }
    if (!error) {
        entry->refs[loop]++;
        if (entry->delivered==(unsigned int)(kind==GPUD_DEATH_DEAD_NAME?MACH_NOTIFY_DEAD_NAME:MACH_NOTIFY_NO_SENDERS)) {
            entry->pending|=1U<<loop; gpud_loop_wake(loop,GPUD_WAKE_MESSAGE);
        }
    }
    pthread_mutex_unlock(&lock);
    return error;
}
void gpud_death_unwatch(unsigned int port, unsigned int kind, unsigned int loop)
{
    pthread_mutex_lock(&lock);
    for (unsigned int i = 0; i < DEATH_SLOTS; i++) {
        struct death_entry *e = &entries[i];
        if (e->port != port || e->kind != kind || e->retiring || loop >= GPUD_LOOP_COUNT) continue;
        if (e->refs[loop]) e->refs[loop]--;
        if (!e->refs[loop]) e->pending &= ~(1U << loop);
        unsigned int refs = 0;
        for (unsigned int l = 0; l < GPUD_LOOP_COUNT; l++) refs += e->refs[l];
        if (refs) break;
        mach_port_t previous = 0;
        mach_port_request_notification(mach_task_self(), port,
            kind == GPUD_DEATH_DEAD_NAME ? MACH_NOTIFY_DEAD_NAME : MACH_NOTIFY_NO_SENDERS,
            0, MACH_PORT_NULL, MACH_MSG_TYPE_MAKE_SEND_ONCE, &previous);
        e->retiring=1;
        if (previous || e->delivered) drop_notice(e);
        if (previous) mach_port_deallocate(mach_task_self(), previous);
        break;
    }
    pthread_mutex_unlock(&lock);
}
int gpud_death_take(unsigned int loop, unsigned int *port, unsigned int *kind)
{
    int found = 0;
    if (loop >= GPUD_LOOP_COUNT) return 0;
    pthread_mutex_lock(&lock);
    for (unsigned int i = 0; i < DEATH_SLOTS; i++) if (entries[i].pending & (1U << loop)) {
        entries[i].pending &= ~(1U << loop); *port = entries[i].port; *kind = entries[i].kind; found = 1; break;
    }
    pthread_mutex_unlock(&lock); return found;
}
void gpud_death_stop(void)
{
    if (running) {
        pthread_mutex_lock(&lock); stopping = 1; pthread_mutex_unlock(&lock);
        mach_msg_header_t message = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0),
            .msgh_remote_port = control, .msgh_size = sizeof(message)};
        mach_msg(&message, MACH_SEND_MSG, sizeof(message), 0, MACH_PORT_NULL, 0, MACH_PORT_NULL);
        pthread_join(worker, NULL); running = 0;
    }
    if (control) {
        mach_port_mod_refs(mach_task_self(), control, MACH_PORT_RIGHT_SEND, -1);
        mach_port_mod_refs(mach_task_self(), control, MACH_PORT_RIGHT_RECEIVE, -1);
    }
    if (port_set) mach_port_mod_refs(mach_task_self(), port_set, MACH_PORT_RIGHT_PORT_SET, -1);
    control = port_set = stopping = 0;
}
