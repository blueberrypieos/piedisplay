/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>
#include "gpud_platform_private.h"
#include "gpud_driver_host.h"

static pthread_mutex_t thread_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t thread_done = PTHREAD_COND_INITIALIZER;
static unsigned long long active_threads;
unsigned long long gpud_thread_count(void)
{
    pthread_mutex_lock(&thread_lock);
    unsigned long long n = active_threads;
    pthread_mutex_unlock(&thread_lock);
    return n;
}
struct thread_start {
    void (*fn)(void *);
    void *arg;
    unsigned int flags;
    const void *owner;
    struct thread_start *prev, *next;
};
static struct thread_start *live_threads;
static __thread const void *thread_owner;
const void *gpud_thread_owner(void) { return thread_owner; }
const void *gpud_thread_owner_set(const void *owner)
{
    const void *prior = thread_owner;
    thread_owner = owner;
    return prior;
}
static int owner_waits(const void *owner)
{
    const void *group = gpud_driver_group(owner);
    for (struct thread_start *s = live_threads; s; s = s->next)
        if (gpud_driver_group(s->owner) == group) return 1;
    return 0;
}
static void unlink_start(struct thread_start *s)
{
    if (s->prev) s->prev->next = s->next;
    else live_threads = s->next;
    if (s->next) s->next->prev = s->prev;
    s->prev = s->next = NULL;
}
static void finish_start(void *arg)
{
    struct thread_start *s = arg;
    gpud_driver_thread_exit();
    pthread_mutex_lock(&thread_lock);
    unlink_start(s);
    free(s);
    active_threads--;
    pthread_cond_broadcast(&thread_done);
    pthread_mutex_unlock(&thread_lock);
}
static void *start_thread(void *arg)
{
    struct thread_start *s = arg;
    pthread_mutex_lock(&thread_lock);
    thread_owner = s->owner;
    pthread_mutex_unlock(&thread_lock);
    pthread_cleanup_push(finish_start, s);
    if (s->flags & GPUD_THREAD_REALTIME) (void)gpud_platform_realtime_thread();
    s->fn(s->arg);
    pthread_cleanup_pop(1);
    return NULL;
}
int gpud_platform_thread_start(void (*fn)(void *), void *arg, unsigned int flags)
{
    if (flags & ~GPUD_THREAD_REALTIME)
        return -EINVAL;
    struct thread_start *s = calloc(1, sizeof(*s));
    if (!s)
        return -ENOMEM;
    s->fn = fn;
    s->arg = arg;
    s->flags = flags;
    s->owner = thread_owner;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_mutex_lock(&thread_lock);
    active_threads++;
    s->next = live_threads;
    if (live_threads) live_threads->prev = s;
    live_threads = s;
    pthread_mutex_unlock(&thread_lock);
    pthread_t id;
    int error = pthread_create(&id, &attr, start_thread, s);
    pthread_attr_destroy(&attr);
    if (error) {
        pthread_mutex_lock(&thread_lock);
        active_threads--;
        unlink_start(s);
        pthread_cond_broadcast(&thread_done);
        pthread_mutex_unlock(&thread_lock);
        free(s);
        return -error;
    }
    return 0;
}
int gpud_threads_drain(unsigned long long timeout_ns)
{
    uint64_t deadline = gpud_platform_uptime_ns() + timeout_ns;
    const void *owner = thread_owner;
    pthread_mutex_lock(&thread_lock);
    while (owner_waits(owner)) {
        uint64_t now = gpud_platform_uptime_ns();
        if (now >= deadline) {
            pthread_mutex_unlock(&thread_lock);
            return -ETIMEDOUT;
        }
        uint64_t left = deadline - now;
        struct timespec ts = { (time_t)(left / 1000000000), (long)(left % 1000000000) };
        pthread_cond_timedwait_relative_np(&thread_done, &thread_lock, &ts);
    }
    pthread_mutex_unlock(&thread_lock);
    return 0;
}
