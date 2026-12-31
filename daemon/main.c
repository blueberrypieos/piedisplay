/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "gpud.h"
#include "gpud_bootfb.h"
#include "gpud_rkvop.h"
#include "gpud_darwin.h"
#include "gpud_trace.h"
#include "gpud_fatal.h"
#include "gpud_gpu_backend.h"
#include "gpud_display_backend.h"
#include "gpud_driver_host.h"
#include "gpud_lock.h"
static int connect_services(unsigned int disabled,unsigned int service_mode,unsigned int drivers)
{
    int status=gpud_process_check();
    if (status) return status;
    int published=service_mode?gpud_piegfx_wait(GPUD_PIEGFX_WAIT_MS):1;
    if (published<0) {
        fprintf(stderr,"pie-gpud: stopped while waiting for PIEGfx\n");
        return -1;
    }
    if (!published) {
        fprintf(stderr,"pie-gpud: PIEGfx not published after waited_ms=%u; waiting until it is loaded\n",GPUD_PIEGFX_WAIT_MS);
        if (gpud_piegfx_wait_absent()<0) {
            fprintf(stderr,"pie-gpud: stopped while waiting for PIEGfx\n");
            return -1;
        }
        fprintf(stderr,"pie-gpud: PIEGfx is loaded now; exiting for service restart\n");
        return 75;
    }
    int display_status=disabled&GPUD_RUN_NO_DISPLAY?0:gpud_connect();
    int gpu_status=drivers?gpud_connect_gpu():0;
    int gpu_missing=drivers?gpu_status==69:display_status==69;
    if (service_mode && (display_status==75 || gpu_status==75)) {
        fprintf(stderr,"pie-gpud: PIEGfx device busy display=%d gpu=%d; exiting for service restart\n",display_status,gpu_status);
        return 75;
    }
    if (service_mode && gpu_missing && (display_status==69 || (disabled&GPUD_RUN_NO_DISPLAY))) {
        fprintf(stderr,"pie-gpud: PIEGfx is not loaded; exiting for service restart\n");
        return 69;
    }
    if (display_status) gpud_display_disable_native();
    status=service_mode?0:(display_status?display_status:gpu_status);
    return status;
}
static int usage(void)
{
    fprintf(stderr, "usage: pie-gpud run [--disable-display] [--disable-gpu]\n"
        "       pie-gpud selftest-shutdown|selftest-queue\n"
        "       pie-gpud driver list\n"
        "       pie-gpud driver NAME COMMAND [ARGUMENTS]\n");
    return 64;
}
int main(int argc, char **argv)
{
    if (gpud_fatal_install()) {
        perror("pie-gpud: fatal diagnostics");
        return 1;
    }
    struct timespec started;
    if (clock_gettime(CLOCK_MONOTONIC, &started)) {
        fprintf(stderr,"pie-gpud: startup clock result=-1 expected=0 errno=%d\n",errno);
        return 1;
    }
    unsigned long long started_ns=(unsigned long long)started.tv_sec*1000000000ULL+started.tv_nsec;
    unsigned int disabled = 0;
    int run = argc >= 2 && !strcmp(argv[1], "run");
    if (argc == 3 && !strcmp(argv[1], "driver") && !strcmp(argv[2], "list")) return gpud_drivers_list(GPUD_DRIVER_DIRECTORY);
    int command = argc >= 4 && !strcmp(argv[1], "driver");
    if (run) {
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "--disable-display")) disabled |= GPUD_RUN_NO_DISPLAY;
            else if (!strcmp(argv[i], "--disable-gpu")) disabled |= GPUD_RUN_NO_GPU;
            else {
                fprintf(stderr, "pie-gpud: unknown run option: %s\n", argv[i]);
                return 64;
            }
        }
    } else if (!command && (argc != 2 || (strcmp(argv[1], "selftest-shutdown") && strcmp(argv[1], "selftest-queue"))))
        return usage();
    if (!command && !run) return strcmp(argv[1], "selftest-queue") ? gpud_selftest_shutdown() : gpud_selftest_queue();
    if (gpud_shutdown_install()) {
        perror("pie-gpud: sigaction");
        return 1;
    }
    fprintf(stderr, "pie-gpud: shutdown grace_seconds=%d adreno_powered_grace_seconds=%d deadline_action=SIGKILL repeated_signals_do_not_extend=1\n",
        GPUD_SHUTDOWN_SECONDS, GPUD_SHUTDOWN_ADRENO_SECONDS);
    if (gpud_trace_open()) return 1;
    unsigned int drivers=0;
    if (command) {
        drivers=gpud_drivers_open(GPUD_DRIVER_DIRECTORY);
        if (!drivers) {
            gpud_drivers_none();
            gpud_display_report(NULL);
            gpud_trace_close();
            return 69;
        }
        if (!gpud_drivers_command(argv[2])) {
            gpud_trace_close();
            return 69;
        }
        int checked=gpud_driver_command_check(argc-3,argv+3);
        if (!checked && gpud_lock_take(GPUD_DRIVER_LOCK,0)) checked=75;
        if (!checked && gpud_job_loaded()) {
            fprintf(stderr, "pie-gpud: the pie-gpud job is loaded; unload it to run driver commands\n");
            checked=75;
        }
        if (checked) {
            gpud_trace_close();
            return checked < 0 ? 1 : checked > 255 ? 255 : checked;
        }
    } else {
        if (gpud_lock_take(GPUD_DRIVER_LOCK,GPUD_LOCK_WAIT_MS)) {
            fprintf(stderr, "pie-gpud: exiting for service restart\n");
            gpud_trace_close();
            return 75;
        }
        drivers=gpud_driver_starts_check(GPUD_DRIVER_START_MARKER)?gpud_drivers_present(GPUD_DRIVER_DIRECTORY):0;
    }
    gpud_phase("daemon.connect.begin", 0, 0);
    int status=connect_services(disabled,run,drivers);
    gpud_phase("daemon.connect.end",0,status);
    if (status) { gpud_trace_close(); return status<0?0:status; }
    if (run && drivers) {
        gpud_driver_starts_begin();
        drivers=gpud_drivers_open(GPUD_DRIVER_DIRECTORY);
        if (drivers) gpud_drivers_probe();
    }
    if (run && !drivers) gpud_drivers_none();
    if (command) gpud_driver_command_setup();
    if (!gpud_gpu_available()) disabled |= GPUD_RUN_NO_GPU;
    if (run && gpud_gpu_available() && gpud_gpu_info()->target==kPIEGfxTargetV3D && gpud_v3d_power_configure(gpud_device_info()->soc)) {
        gpud_driver_starts_release();
        gpud_driver_starts_finish(!gpud_disconnect());
        gpud_trace_close();
        return 64;
    }
    if (run) {
        int error=gpud_runtime_start();
        if (!gpud_gpu_available()) disabled |= GPUD_RUN_NO_GPU;
        if (error) {
            fprintf(stderr, "pie-gpud: runtime start failed result=%d\n", error);
            gpud_driver_starts_release();
            gpud_driver_starts_finish(!gpud_disconnect());
            gpud_trace_close();
            return 1;
        }
    }
    int command_status = 0;
    if (!run) command_status = gpud_driver_command(argc - 3, argv + 3);
    status = run ? gpud_run(disabled,started_ns) : command_status;
    gpud_phase("daemon.runtime.stop.begin", 0, status);
    int unclean = 0;
    if (run && gpud_runtime_stop()) {
        fprintf(stderr, "pie-gpud: runtime did not stop cleanly\n");
        status = unclean = 1;
    }
    gpud_phase("daemon.runtime.stop.end", 0, status);
    struct gpud_counts counts;
    gpud_get_counts(&counts);
    fprintf(stderr, "pie-gpud: teardown allocations=%llu buffers=%llu mappings=%llu threads=%llu handles=%llu\n",
        counts.allocations, counts.buffers, counts.mappings, counts.threads, counts.handles);
    fprintf(stderr, "pie-gpud: retained console buffers=%llu bytes=%llu owner=PIEGfx\n", counts.console_buffers, counts.console_bytes);
    unsigned int refusals=gpud_release_refusals(), display_refusals=gpud_release_display_refusals();
    fprintf(stderr, "pie-gpud: release refusals=%u display=%u other=%u expected_other=0; Busy is retained without stopping requests\n",
        refusals,display_refusals,refusals-display_refusals);
    unsigned long long freed, batches, held, slow;
    gpud_release_totals(&freed, &batches, &held, &slow);
    fprintf(stderr, "pie-gpud: release totals freed=%llu batches=%llu held_for_retirement=%llu slow=%llu\n", freed, batches, held, slow);
    if (!run && refusals) status=1;
    if (counts.console_buffers > 1 || counts.allocations || counts.buffers || counts.mappings || counts.threads || counts.handles ||
        gpud_memory_errors() || gpud_interrupt_errors() || gpud_scheduling_errors()) status = unclean = 1;
    gpud_phase("daemon.disconnect.begin", 0, status);
    if (gpud_disconnect()) status = unclean = 1;
    if (run) gpud_driver_starts_finish(!unclean);
    gpud_phase("daemon.disconnect.end", 0, status);
    if (gpud_trace_close()) status = 1;
    if (command_status) return command_status < 0 ? 1 : command_status > 255 ? 255 : command_status;
    return status ? 1 : 0;
}
