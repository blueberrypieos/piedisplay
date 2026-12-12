/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include <errno.h>
#include <string.h>
#include "gpud_loop.h"
struct timer { unsigned int id; unsigned long long deadline; gpud_loop_timer_fn fn; void *context; };
static struct { struct timer heap[GPUD_LOOP_TIMERS]; unsigned int count; } timers[GPUD_LOOP_COUNT];
static void swap(struct timer *a, struct timer *b) { struct timer t = *a; *a = *b; *b = t; }
static void down(unsigned int loop, unsigned int index)
{
    struct timer *heap = timers[loop].heap;
    for (;;) {
        unsigned int child = index * 2 + 1;
        if (child >= timers[loop].count) break;
        if (child + 1 < timers[loop].count && heap[child + 1].deadline < heap[child].deadline) child++;
        if (heap[index].deadline <= heap[child].deadline) break;
        swap(&heap[index], &heap[child]); index = child;
    }
}
void gpud_loop_timer_cancel(unsigned int loop, unsigned int id)
{
    if (loop >= GPUD_LOOP_COUNT) return;
    for (unsigned int i = 0; i < timers[loop].count; i++) if (timers[loop].heap[i].id == id) {
        timers[loop].heap[i] = timers[loop].heap[--timers[loop].count];
        for (unsigned int n = timers[loop].count / 2; n; n--) down(loop, n - 1);
        return;
    }
}
int gpud_loop_timer_set(unsigned int loop, unsigned int id, unsigned long long deadline, gpud_loop_timer_fn fn, void *context)
{
    if (loop >= GPUD_LOOP_COUNT || !fn) return -EINVAL;
    gpud_loop_timer_cancel(loop, id);
    unsigned int index = timers[loop].count;
    if (index == GPUD_LOOP_TIMERS) return -ENOSPC;
    timers[loop].count++;
    timers[loop].heap[index] = (struct timer){id, deadline, fn, context};
    while (index) {
        unsigned int parent = (index - 1) / 2;
        if (timers[loop].heap[parent].deadline <= timers[loop].heap[index].deadline) break;
        swap(&timers[loop].heap[parent], &timers[loop].heap[index]); index = parent;
    }
    return 0;
}
unsigned long long gpud_loop_timer_deadline(unsigned int loop)
{ return timers[loop].count ? timers[loop].heap[0].deadline : ~0ULL; }
void gpud_loop_timers_run(unsigned int loop, unsigned long long now)
{
    for (unsigned int n = 0; n < GPUD_LOOP_TIMERS && timers[loop].count && timers[loop].heap[0].deadline <= now; n++) {
        struct timer timer = timers[loop].heap[0];
        gpud_loop_timer_cancel(loop, timer.id);
        timer.fn(timer.context, now);
    }
}
void gpud_loop_timers_clear(unsigned int loop) { memset(&timers[loop], 0, sizeof(timers[loop])); }
