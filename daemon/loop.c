/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include <IOSurface/IOSurfaceTimeline.h>
#include <mach/mach.h>
#include <mach/thread_info.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "gpud_loop.h"
#include "gpud_platform_private.h"
struct loop_state {
    unsigned int port, timeline, pending, stats, writers, port_set, watchdog, unbounded, thread;
    struct { unsigned int port; gpud_loop_source_fn fn; void *context; } sources[GPUD_LOOP_SOURCES];
    unsigned long long counts[5];
    struct gpud_stats_cpu cpu;
};
static struct loop_state loops[GPUD_LOOP_COUNT];
static struct gpud_loop_requests requests[GPUD_LOOP_COUNT];
static void loop_report(unsigned long long elapsed);
unsigned long long gpud_loop_now(void)
{
    return gpud_platform_uptime_ns();
}
unsigned int gpud_stats_thread_self(void) { return pthread_mach_thread_np(pthread_self()); }
unsigned long long gpud_stats_thread_cpu(unsigned int thread)
{
    thread_basic_info_data_t info = {0};
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    if (!thread || thread_info(thread, THREAD_BASIC_INFO, (thread_info_t)&info, &count)) return 0;
    return ((unsigned long long)info.user_time.seconds + info.system_time.seconds) * 1000000000ULL +
        ((unsigned long long)info.user_time.microseconds + info.system_time.microseconds) * 1000ULL;
}
static int stats_state = -1, stats_started;
static gpud_stats_fn stats_reports[GPUD_STATS_REPORTS];
static unsigned int stats_report_count;
static pthread_mutex_t stats_lock = PTHREAD_MUTEX_INITIALIZER;
int gpud_stats_enabled(void)
{
    int state = __atomic_load_n(&stats_state, __ATOMIC_RELAXED);
    if (state < 0) {
        const char *value = getenv("GPUD_LOOP_STATS");
        state = value && !strcmp(value, "1");
        __atomic_store_n(&stats_state, state, __ATOMIC_RELAXED);
    }
    return state;
}
static void *stats_reporter(void *unused)
{
    (void)unused;
    unsigned long long last = gpud_loop_now();
    for (;;) {
        struct timespec delay = { (time_t)(GPUD_STATS_PERIOD_NS / 1000000000ULL), 0 };
        while (nanosleep(&delay, &delay) && errno == EINTR) { }
        unsigned long long now = gpud_loop_now(), elapsed = now > last ? now - last : 1;
        gpud_stats_fn reports[GPUD_STATS_REPORTS];
        pthread_mutex_lock(&stats_lock);
        unsigned int count = stats_report_count;
        memcpy(reports, stats_reports, sizeof(reports));
        pthread_mutex_unlock(&stats_lock);
        for (unsigned int i = 0; i < count; i++) reports[i](elapsed);
        last = now;
    }
    return NULL;
}
int gpud_stats_register(gpud_stats_fn fn)
{
    if (!gpud_stats_enabled()) return 0;
    int error = 0;
    pthread_mutex_lock(&stats_lock);
    unsigned int i = 0;
    while (i < stats_report_count && stats_reports[i] != fn) i++;
    if (i == stats_report_count) {
        if (i < GPUD_STATS_REPORTS) stats_reports[stats_report_count++] = fn;
        else error = -ENOSPC;
    }
    if (!error && !stats_started) {
        pthread_t thread;
        pthread_attr_t attributes;
        error = pthread_attr_init(&attributes);
        if (!error) error = pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
        if (!error) error = pthread_create(&thread, &attributes, stats_reporter, NULL);
        pthread_attr_destroy(&attributes);
        if (error) error = -error;
        else stats_started = 1;
    }
    pthread_mutex_unlock(&stats_lock);
    if (error) fprintf(stderr, "pie-gpud: statistics report result=%d expected=0\n", error);
    return error;
}
unsigned int gpud_loop_port(unsigned int loop) { return __atomic_load_n(&loops[loop].port, __ATOMIC_SEQ_CST); }
unsigned int gpud_loop_timeline_port(unsigned int loop) { return loops[loop].timeline; }
int gpud_loop_open(unsigned int loop, unsigned int port_set)
{
    struct loop_state *state = &loops[loop];
    state->port_set = port_set;
    mach_port_t port = 0;
    kern_return_t error = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port);
    mach_port_limits_t limits = { .mpl_qlimit = 1 };
    if (!error) error = mach_port_set_attributes(mach_task_self(), port, MACH_PORT_LIMITS_INFO,
        (mach_port_info_t)&limits, MACH_PORT_LIMITS_INFO_COUNT);
    if (!error) error = mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND);
    if (!error) error = mach_port_move_member(mach_task_self(), port, port_set);
    if (!error) error = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &state->timeline);
    if (!error) {
        limits.mpl_qlimit = MACH_PORT_QLIMIT_LARGE;
        error = mach_port_set_attributes(mach_task_self(), state->timeline, MACH_PORT_LIMITS_INFO,
            (mach_port_info_t)&limits, MACH_PORT_LIMITS_INFO_COUNT);
    }
    if (!error) error = mach_port_move_member(mach_task_self(), state->timeline, port_set);
    __atomic_store_n(&state->port, port, __ATOMIC_RELEASE);
    if (error) { gpud_loop_close(loop); return -1; }
    state->stats = gpud_stats_enabled();
    if (state->stats) gpud_stats_register(loop_report);
    return 0;
}
void gpud_loop_close(unsigned int loop)
{
    struct loop_state *state = &loops[loop];
    mach_port_t port = __atomic_exchange_n(&state->port, 0, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&state->writers, __ATOMIC_SEQ_CST)) sched_yield();
    if (port) {
        mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_SEND, -1);
        mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1);
    }
    if (state->timeline) mach_port_mod_refs(mach_task_self(), state->timeline, MACH_PORT_RIGHT_RECEIVE, -1);
    state->timeline = 0;
    __atomic_store_n(&state->thread, 0, __ATOMIC_RELAXED);
    gpud_loop_drain(&state->pending);
    gpud_loop_timers_clear(loop);
    memset(state->sources, 0, sizeof(state->sources));
}
void gpud_loop_wake(unsigned int loop, unsigned int reason)
{
    unsigned int port = gpud_loop_port(loop);
    if (!port) return;
    struct loop_state *state = &loops[loop];
    __atomic_add_fetch(&state->writers, 1, __ATOMIC_SEQ_CST);
    if (port == gpud_loop_port(loop) && gpud_loop_mark(&state->pending, reason)) {
        mach_msg_header_t message = { .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0),
            .msgh_remote_port = port, .msgh_size = sizeof(message), .msgh_id = 0x50494557 };
        if (mach_msg(&message, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(message), 0, MACH_PORT_NULL, 0, MACH_PORT_NULL) ==
            MACH_SEND_TIMED_OUT) mach_msg_destroy(&message);
    }
    __atomic_sub_fetch(&state->writers, 1, __ATOMIC_SEQ_CST);
}
unsigned int gpud_loop_pending(unsigned int loop) { return __atomic_load_n(&loops[loop].pending,__ATOMIC_ACQUIRE); }
unsigned int gpud_loop_take(unsigned int loop) { return gpud_loop_drain(&loops[loop].pending); }
int gpud_loop_notification(unsigned int loop, const void *message, unsigned int size)
{
    const mach_msg_header_t *header = message;
    kern_return_t result = 0;
    return header->msgh_local_port == loops[loop].timeline &&
        IOSurfaceTimelinePIEParseNotification(header, size, NULL, NULL, NULL, &result);
}
void gpud_loop_request(unsigned int loop, unsigned int opcode)
{
    if (loop < GPUD_LOOP_COUNT) requests[loop].opcode = opcode < GPUD_LOOP_OPCODES ? opcode : GPUD_LOOP_OPCODES - 1;
}
static void loop_request_done(struct gpud_loop_requests *r, unsigned long long wall)
{
    unsigned int bucket = r->opcode;
    r->opcode = 0;
    __atomic_add_fetch(&r->count[bucket], 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&r->wall[bucket], wall, __ATOMIC_RELAXED);
    if (wall > __atomic_load_n(&r->max[bucket], __ATOMIC_RELAXED)) __atomic_store_n(&r->max[bucket], wall, __ATOMIC_RELAXED);
}
static void loop_requests_print(const char *name, struct gpud_loop_requests *r, unsigned long long elapsed)
{
    for (unsigned int i = 0; i < GPUD_LOOP_OPCODES; i++) {
        unsigned long long count = __atomic_exchange_n(&r->count[i], 0, __ATOMIC_RELAXED);
        unsigned long long wall = __atomic_exchange_n(&r->wall[i], 0, __ATOMIC_RELAXED);
        unsigned long long max = __atomic_exchange_n(&r->max[i], 0, __ATOMIC_RELAXED);
        if (elapsed && count)
            fprintf(stderr, "pie-gpud: loop=%s opcode=%u requests_hz=%.2f wall_us_each=%.1f wall_max_us=%.1f\n",
                name, i, count * 1e9 / elapsed, wall / 1e3 / count, max / 1e3);
    }
}
static void loop_report(unsigned long long elapsed)
{
    for (unsigned int loop = 0; loop < GPUD_LOOP_COUNT; loop++) {
        struct loop_state *state = &loops[loop];
        unsigned long long counts[5];
        for (unsigned int i = 0; i < 5; i++) counts[i] = __atomic_exchange_n(&state->counts[i], 0, __ATOMIC_RELAXED);
        unsigned int thread = __atomic_load_n(&state->thread, __ATOMIC_ACQUIRE);
        const char *name = loop == GPUD_LOOP_GPU ? "gpu" : "display";
        if (!thread) { loop_requests_print(name, &requests[loop], 0); continue; }
        unsigned long long used = gpud_stats_cpu_delta(&state->cpu, thread, gpud_stats_thread_cpu(thread));
        fprintf(stderr, "pie-gpud: loop=%s elapsed_ns=%llu message_hz=%.2f gpu_hz=%.2f timeline_hz=%.2f display_hz=%.2f timeout_hz=%.2f cpu_ns=%llu cpu_percent=%.2f\n",
            name, elapsed, counts[0] * 1e9 / elapsed, counts[1] * 1e9 / elapsed, counts[2] * 1e9 / elapsed,
            counts[3] * 1e9 / elapsed, counts[4] * 1e9 / elapsed, used, used * 100.0 / elapsed);
        loop_requests_print(name, &requests[loop], elapsed);
    }
}
void gpud_loop_stats(unsigned int loop, unsigned int reasons)
{
    struct loop_state *state = &loops[loop];
    if (!state->stats) return;
    if (!state->thread) {
        unsigned int thread = gpud_stats_thread_self();
        state->cpu = (struct gpud_stats_cpu){ thread, gpud_stats_thread_cpu(thread) };
        __atomic_store_n(&state->thread, thread, __ATOMIC_RELEASE);
    }
    for (unsigned int i = 0; i < 5; i++) if (reasons & (1U << i)) __atomic_add_fetch(&state->counts[i], 1, __ATOMIC_RELAXED);
}

int gpud_loop_source(unsigned int loop, unsigned int port, gpud_loop_source_fn fn, void *context)
{
    struct loop_state *state = &loops[loop];
    for (unsigned int i = 0; i < GPUD_LOOP_SOURCES; i++) if (!state->sources[i].port || state->sources[i].port == port) {
        state->sources[i].port = port; state->sources[i].fn = fn; state->sources[i].context = context;
        return mach_port_move_member(mach_task_self(), port, state->port_set) ? -1 : 0;
    }
    return -1;
}
void gpud_loop_remove(unsigned int loop, unsigned int port)
{
    for (unsigned int i = 0; i < GPUD_LOOP_SOURCES; i++) if (loops[loop].sources[i].port == port) {
        memset(&loops[loop].sources[i], 0, sizeof(loops[loop].sources[i]));
        mach_port_move_member(mach_task_self(), port, MACH_PORT_NULL); break;
    }
}
void gpud_loop_unbounded(unsigned int loop, int unbounded)
{
    if (loop < GPUD_LOOP_COUNT) __atomic_store_n(&loops[loop].unbounded, unbounded != 0, __ATOMIC_RELAXED);
}
int gpud_loop_step(unsigned int loop, void *buffer, unsigned int size, unsigned long long deadline)
{
    unsigned long long now = gpud_loop_now();
    gpud_loop_timers_run(loop, now);
    unsigned long long timer = gpud_loop_timer_deadline(loop);
    if (timer < deadline) deadline = timer;
    memset(buffer, 0, size);
    mach_msg_header_t *header = buffer;
    int unbounded = __atomic_load_n(&loops[loop].unbounded, __ATOMIC_RELAXED);
    int forever = gpud_loop_waits_forever(deadline, unbounded);
    kern_return_t result = mach_msg(header, MACH_RCV_MSG | (forever ? 0 : MACH_RCV_TIMEOUT) |
        MACH_RCV_TRAILER_TYPE(MACH_MSG_TRAILER_FORMAT_0) | MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT),
        0, size, loops[loop].port_set, forever ? MACH_MSG_TIMEOUT_NONE : gpud_loop_timeout(now, deadline, unbounded), MACH_PORT_NULL);
    unsigned int reasons = gpud_loop_take(loop);
    if (!result) {
        size_t offset = ((size_t)header->msgh_size + 3) & ~(size_t)3;
        const mach_msg_audit_trailer_t *audit = NULL;
        if (offset <= size && size - offset >= sizeof(*audit)) {
            const mach_msg_audit_trailer_t *candidate = (const void *)((const char *)buffer + offset);
            if (candidate->msgh_trailer_type == MACH_MSG_TRAILER_FORMAT_0 && candidate->msgh_trailer_size >= sizeof(*candidate)) audit = candidate;
        }
        if (gpud_loop_notification(loop, buffer, size)) reasons |= GPUD_WAKE_TIMELINE;
        else for (unsigned int i = 0; i < GPUD_LOOP_SOURCES; i++) if (loops[loop].sources[i].port == header->msgh_local_port) {
            reasons |= GPUD_WAKE_MESSAGE;
            unsigned long long wall = 0;
            if (loops[loop].stats) { requests[loop].opcode = 0; wall = gpud_loop_now(); }
            loops[loop].sources[i].fn(loops[loop].sources[i].context, buffer, audit ? &audit->msgh_audit : NULL);
            if (loops[loop].stats) loop_request_done(&requests[loop], gpud_loop_now() - wall);
            break;
        }
        mach_msg_destroy(header);
    } else if (result == MACH_RCV_TIMED_OUT) {
        reasons |= GPUD_WAKE_TIMEOUT;
        if (!unbounded && deadline > now + GPUD_LOOP_SAFETY_NS && !loops[loop].watchdog++)
            fprintf(stderr, "pie-gpud: loop=%u watchdog fired; no registered deadline before receive bound\n", loop);
    } else if (result != MACH_RCV_INTERRUPTED && result != MACH_RCV_TOO_LARGE) return -1;
    gpud_loop_timers_run(loop, gpud_loop_now());
    gpud_loop_stats(loop, reasons);
    return 0;
}
