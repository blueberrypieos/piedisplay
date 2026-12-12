/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_LOOP_H
#define GPUD_LOOP_H
#include "gpud_platform_private.h"
#define GPUD_LOOP_SAFETY_NS 100000000ULL
static inline int gpud_loop_mark(unsigned int *pending, unsigned int reason)
{
    return __atomic_fetch_or(pending, reason, __ATOMIC_RELEASE) == 0;
}
static inline unsigned int gpud_loop_drain(unsigned int *pending)
{
    return __atomic_exchange_n(pending, 0, __ATOMIC_ACQUIRE);
}
#define GPUD_LOOP_LONGEST_NS 3600000000000ULL
static inline unsigned int gpud_loop_timeout(unsigned long long now, unsigned long long deadline, int unbounded)
{
    unsigned long long delta = deadline <= now ? 0 : deadline - now;
    unsigned long long bound = unbounded ? GPUD_LOOP_LONGEST_NS : GPUD_LOOP_SAFETY_NS;
    if (delta > bound) delta = bound;
    return (unsigned int)((delta + 999999ULL) / 1000000ULL);
}
static inline int gpud_loop_waits_forever(unsigned long long deadline, int unbounded)
{
    return unbounded && deadline == ~0ULL;
}
static inline unsigned long long gpud_loop_rearm(unsigned long long armed, unsigned long long due,
    unsigned long long now, unsigned long long spacing)
{
    if (due == ~0ULL) return armed;
    unsigned long long earliest = now > ~0ULL - 1 - spacing ? ~0ULL - 1 : now + spacing;
    if (due < earliest) due = earliest;
    return due < armed ? due : armed;
}
#define GPUD_LOOP_TIMERS 32U
#define GPUD_LOOP_SOURCES 16U
#define GPUD_LOOP_OPCODES 32U
struct gpud_loop_requests {
    unsigned int opcode;
    unsigned long long count[GPUD_LOOP_OPCODES], wall[GPUD_LOOP_OPCODES], max[GPUD_LOOP_OPCODES];
};
#define GPUD_STATS_PERIOD_NS 10000000000ULL
#define GPUD_STATS_REPORTS 8U
struct gpud_stats_cpu { unsigned int thread; unsigned long long cpu; };
static inline unsigned long long gpud_stats_cpu_delta(struct gpud_stats_cpu *last, unsigned int thread,
    unsigned long long cpu)
{
    unsigned long long used = thread == last->thread && cpu >= last->cpu ? cpu - last->cpu : 0;
    last->thread = thread; last->cpu = cpu;
    return used;
}
typedef void (*gpud_stats_fn)(unsigned long long elapsed);
typedef void (*gpud_loop_timer_fn)(void *, unsigned long long);
typedef void (*gpud_loop_source_fn)(void *, void *, const void *);
int gpud_loop_timer_set(unsigned int, unsigned int, unsigned long long, gpud_loop_timer_fn, void *);
void gpud_loop_timer_cancel(unsigned int, unsigned int);
unsigned long long gpud_loop_timer_deadline(unsigned int);
void gpud_loop_timers_run(unsigned int, unsigned long long);
void gpud_loop_timers_clear(unsigned int);
int gpud_loop_source(unsigned int, unsigned int, gpud_loop_source_fn, void *);
void gpud_loop_remove(unsigned int, unsigned int);
int gpud_loop_step(unsigned int, void *, unsigned int, unsigned long long);
int gpud_loop_open(unsigned int loop, unsigned int port_set);
void gpud_loop_close(unsigned int loop);
unsigned int gpud_loop_port(unsigned int loop);
unsigned int gpud_loop_timeline_port(unsigned int loop);
unsigned int gpud_loop_pending(unsigned int loop);
unsigned int gpud_loop_take(unsigned int loop);
int gpud_loop_notification(unsigned int loop, const void *message, unsigned int size);
void gpud_loop_stats(unsigned int loop, unsigned int reasons);
void gpud_loop_unbounded(unsigned int loop, int unbounded);
void gpud_loop_request(unsigned int loop, unsigned int opcode);
unsigned long long gpud_loop_now(void);
int gpud_stats_enabled(void);
int gpud_stats_register(gpud_stats_fn fn);
unsigned long long gpud_stats_thread_cpu(unsigned int thread);
unsigned int gpud_stats_thread_self(void);
#endif
