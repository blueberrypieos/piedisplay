/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */

#include <errno.h>
#include <execinfo.h>
#include <mach/mach_time.h>
#include <mach/mach.h>
#include <mach/thread_policy.h>
#include <pthread.h>
#include <servers/bootstrap.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "gpud_platform_private.h"
#include "gpud.h"
#include "gpud_darwin.h"
#include "gpud_driver_host.h"

int gpud_job_loaded(void)
{
    const char *const names[] = { GPUD_DISPLAY_SERVICE, GPUD_GPU_SERVICE };
    for (unsigned int i = 0; i < 2; i++) {
        mach_port_t port = MACH_PORT_NULL;
        if (bootstrap_look_up(bootstrap_port, (char *)names[i], &port) == KERN_SUCCESS && MACH_PORT_VALID(port)) {
            mach_port_deallocate(mach_task_self(), port);
            return 1;
        }
    }
    return 0;
}
static unsigned int scheduling_errors;
unsigned int gpud_scheduling_errors(void) { return __atomic_load_n(&scheduling_errors, __ATOMIC_RELAXED); }
static mach_timebase_info_data_t timebase;
static pthread_once_t time_once = PTHREAD_ONCE_INIT;

static void init_timebase(void)
{
    int error=mach_timebase_info(&timebase);
    if (error || !timebase.denom) {
        fprintf(stderr,"pie-gpud: mach timebase result=%#x expected=0 numerator=%u denominator=%u expected positive\n",
            (unsigned int)error,timebase.numer,timebase.denom);
        abort();
    }
}
uint64_t gpud_platform_uptime_ns(void)
{
    pthread_once(&time_once, init_timebase);
    return (uint64_t)((__uint128_t)mach_absolute_time() * timebase.numer / timebase.denom);
}
void gpud_sleep_us(uint64_t us)
{
    struct timespec pause = { (time_t)(us / 1000000), (long)(us % 1000000) * 1000 };
    while (nanosleep(&pause, &pause) && errno == EINTR && !gpud_should_stop()) {}
}

int gpud_platform_realtime_thread(void)
{
    pthread_once(&time_once, init_timebase);
    thread_time_constraint_policy_data_t policy = {
        .period = (uint32_t)((__uint128_t)10000000 * timebase.denom / timebase.numer),
        .computation = (uint32_t)((__uint128_t)500000 * timebase.denom / timebase.numer),
        .constraint = (uint32_t)((__uint128_t)1000000 * timebase.denom / timebase.numer),
        .preemptible = TRUE,
    };
    mach_port_t thread = mach_thread_self();
    kern_return_t error = thread_policy_set(thread, THREAD_TIME_CONSTRAINT_POLICY,
        (thread_policy_t)&policy, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
    if (!error) {
        thread_time_constraint_policy_data_t actual = {0};
        mach_msg_type_number_t count = THREAD_TIME_CONSTRAINT_POLICY_COUNT;
        boolean_t defaults = FALSE;
        error = thread_policy_get(thread, THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&actual, &count, &defaults);
        if (!error && (defaults || count != THREAD_TIME_CONSTRAINT_POLICY_COUNT ||
            actual.period != policy.period || actual.computation != policy.computation ||
            actual.constraint != policy.constraint || actual.preemptible != policy.preemptible)) error = KERN_FAILURE;
        fprintf(stderr, "pie-gpud: time-constraint policy result=%#x defaults=%u expected=0 count=%u expected=%u period=%u expected=%u computation=%u expected=%u constraint=%u expected=%u preemptible=%u expected=1\n",
            error, defaults, count, THREAD_TIME_CONSTRAINT_POLICY_COUNT, actual.period, policy.period,
            actual.computation, policy.computation, actual.constraint, policy.constraint, actual.preemptible);
    }
    if (error) __atomic_add_fetch(&scheduling_errors, 1, __ATOMIC_RELAXED);
    mach_port_deallocate(mach_task_self(), thread);
    return (int)error;
}
static void backtrace_log(const char *s)
{
    void *frames[32];
    fprintf(stderr, "%s\n", s);
    int n = backtrace(frames, 32);
    backtrace_symbols_fd(frames, n, STDERR_FILENO);
}
void gpud_platform_panic(const char *s)
{
    backtrace_log(s);
    fflush(stderr);
    abort();
}
