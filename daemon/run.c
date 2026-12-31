/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <stdio.h>
#include <time.h>
#include "gpud.h"
#include "gpud_trace.h"
#include "gpud_display_backend.h"
#include "gpud_rkvop.h"
#include "gpud_hud.h"
#include "gpud_console_budget.h"
#include "gpud_gpu_backend.h"
#include "gpud_loop.h"
#include "gpud_death.h"
#include "gpud_driver_host.h"
#include "gpud_timeline.h"
#include "gpud_settings.h"
static int maintenance_error,settled,restarting;
static unsigned long long stable_from;
static unsigned long long monotonic_ns(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC,&now)) return 0;
    return (unsigned long long)now.tv_sec*1000000000ULL+(unsigned long long)now.tv_nsec;
}
#define GPUD_RETRY_TIMER 2U
#define GPUD_RETRY_SPACING_NS 10000000ULL
static void retry_timer(void *context, unsigned long long now);
static void arm_retry(unsigned long long now)
{
    unsigned long long deadline = gpud_retry_display_deadline(now);
    if (deadline == ~0ULL || deadline >= now + 1000000000ULL) {
        gpud_loop_timer_cancel(GPUD_LOOP_DISPLAY, GPUD_RETRY_TIMER);
        return;
    }
    if (deadline < now + GPUD_RETRY_SPACING_NS) deadline = now + GPUD_RETRY_SPACING_NS;
    gpud_loop_timer_set(GPUD_LOOP_DISPLAY, GPUD_RETRY_TIMER, deadline, retry_timer, NULL);
}
static void retry_timer(void *context, unsigned long long now)
{
    (void)context;
    if (gpud_retry_display_deadline(now) <= now) gpud_retry_buffers();
    arm_retry(now);
}
void gpud_retry_soon(void)
{
    gpud_loop_timer_set(GPUD_LOOP_DISPLAY, GPUD_RETRY_TIMER, gpud_loop_now(), retry_timer, NULL);
}
static void maintenance(void *context, unsigned long long now)
{
    (void)context;
    unsigned int outputs;
    if (!maintenance_error) maintenance_error = gpud_gpu_service_status();
    if (gpud_display_available() && !gpud_display_service_owns()) {
        int error = gpud_display_console_status(&outputs);
        if (error && !gpud_console_memory_short(error) && gpud_display_available())
            fprintf(stderr, "pie-gpud: display console maintenance result=%d\n", error);
    }
    if (gpud_interrupt_errors() || gpud_memory_errors() || gpud_scheduling_errors() || gpud_timelines_retry()) maintenance_error = -5;
    if (gpud_retry_deadline(now) <= now) gpud_retry_buffers();
    settled|=gpud_driver_starts_settle(stable_from,now,gpud_gpu_service_initialized());
    arm_retry(now);
    gpud_loop_timer_set(GPUD_LOOP_DISPLAY,0,now+1000000000ULL,maintenance,NULL);
}
int gpud_display_restarting(void)
{
    if (!restarting && gpud_native_display_kept()) {
        restarting=settled?1:-1;
        fprintf(stderr,"pie-gpud: the kernel keeps the display; %s\n",settled?
            "ending so that launchd starts the service again":"this start is not stable yet, going on without a display");
    }
    return restarting>0;
}
int gpud_run(unsigned int disabled,unsigned long long started_ns)
{
    maintenance_error=settled=restarting=0;
    stable_from=gpud_loop_now();
    unsigned long long run_began=monotonic_ns();
    gpud_settings_load();
    gpud_phase("daemon.graphics.begin",0,0);
    int error=gpud_graphics_start();
    if (!gpud_gpu_available()) disabled|=GPUD_RUN_NO_GPU;
    gpud_phase("daemon.graphics.end",0,error);
    if (error) { gpud_display_report(NULL); gpud_driver_starts_release(); return 1; }
    unsigned long long graphics_done=monotonic_ns();
    gpud_console_defer(1);
    gpud_phase("daemon.display.begin",disabled,0);
    int display_error=disabled&GPUD_RUN_NO_DISPLAY ? -19 : gpud_display_start();
    if (disabled&GPUD_RUN_NO_DISPLAY) gpud_display_report(NULL);
    gpud_phase("daemon.display.end",disabled,display_error);
    unsigned long long display_done=monotonic_ns();
    if (display_error)
        fprintf(stderr,"pie-gpud: run display unavailable result=%d expected=0 disabled=%u; GPU service remains enabled\n",display_error,!!(disabled&GPUD_RUN_NO_DISPLAY));
    if (gpud_death_start()) {
        gpud_console_defer(0);
        int stopped=gpud_display_stop();
        if (!gpud_graphics_stop() && !stopped) gpud_driver_starts_release();
        return 1;
    }
    int display_started=gpud_display_service_start();
    if (!display_started) {
        unsigned long long ready=monotonic_ns();
        fprintf(stderr,"pie-gpud: display service ready elapsed_ns=%llu connect_ns=%llu graphics_ns=%llu display_start_ns=%llu console_deferred=%d\n",
            ready-started_ns,run_began-started_ns,graphics_done-run_began,display_done-graphics_done,gpud_console_pending());
    }
    gpud_console_defer(0);
    int gpu_started=gpud_gpu_service_start(!(disabled&GPUD_RUN_NO_GPU));
    error=display_started ? display_started : gpu_started;
    if (!gpu_started) {
        struct timespec checked_in;
        int timed=clock_gettime(CLOCK_MONOTONIC,&checked_in);
        if (timed) {
            fprintf(stderr,"pie-gpud: GPU startup clock result=%d expected=0 errno=%d\n",timed,errno);
            error=-5;
        } else {
            unsigned long long now=(unsigned long long)checked_in.tv_sec*1000000000ULL+checked_in.tv_nsec;
            fprintf(stderr,"pie-gpud: GPU startup elapsed_ns=%llu start_ns=%llu checkin_ns=%llu\n",now-started_ns,started_ns,now);
        }
    }
    fprintf(stderr,"pie-gpud: run display_available=%d GPU_enabled=%u; SIGINT or SIGTERM exits\n",gpud_display_available(),!(disabled&GPUD_RUN_NO_GPU));
    int release=error!=0;
    gpud_loop_timer_set(GPUD_LOOP_DISPLAY,0,gpud_loop_now(),maintenance,NULL);
    while (!error && !maintenance_error && !gpud_should_stop()) {
        error=gpud_display_service_step();
        if (!error && gpud_display_restarting()) error=-5;
    }
    if (!error) error=maintenance_error;
    if (!error && gpud_should_stop()) release=1;
    gpud_phase("daemon.services.stop.begin",disabled,error);
    int gpu_stopped=!gpu_started?gpud_gpu_service_stop():0;
    int display_stopped=!display_started?gpud_display_service_stop():0;
    gpud_death_stop();
    int backend_stopped = gpud_display_stop();
    gpud_hud_fini();
    int shared_stopped=gpud_graphics_stop();
    gpud_shutdown_log();
    gpud_phase("daemon.services.stop.end",disabled,error || gpu_stopped || display_stopped || backend_stopped || shared_stopped);
    int unclean=gpu_stopped || display_stopped || backend_stopped || shared_stopped ||
        gpud_memory_errors() || gpud_interrupt_errors() || gpud_scheduling_errors();
    if (release && !unclean) gpud_driver_starts_release();
    return error || unclean?1:0;
}
