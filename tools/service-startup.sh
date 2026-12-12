#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause
# Copyright (c) 2026 The Blueberry Pie OS Authors
# Usage: source service-startup.sh; gpud_service_startup LOG SECONDS ALIVE. Returns 0 ready, 1 waiting, 2 failed.
gpud_service_startup()
{
    gpud_start_log=$1
    gpud_start_seconds=$2
    gpud_start_alive=$3
    if [ ! -r "$gpud_start_log" ]; then
        printf 'GPU startup FAIL log=%s readable=0 expected=1\n' "$gpud_start_log" >&2
        return 2
    fi
    gpud_start_display=$(grep -c 'display service checked in name=' "$gpud_start_log" || true)
    gpud_start_gpu=$(grep -c 'GPU service checked in name=' "$gpud_start_log" || true)
    gpud_start_records=$(grep -c '^pie-gpud: GPU startup elapsed_ns=' "$gpud_start_log" || true)
    gpud_start_ns=$(sed -n 's/^pie-gpud: GPU startup elapsed_ns=\([^ ]*\).*/\1/p' "$gpud_start_log")
    gpud_start_valid=0
    case "$gpud_start_ns" in
        ''|*[!0-9]*) ;;
        *)
            if [ "${#gpud_start_ns}" -le 11 ] && [ "$gpud_start_ns" -le 15000000000 ]; then gpud_start_valid=1; fi ;;
    esac
    if [ "$gpud_start_alive" -eq 1 ] && [ "$gpud_start_display" -eq 1 ] && [ "$gpud_start_gpu" -eq 1 ] &&
       [ "$gpud_start_records" -eq 1 ] && [ "$gpud_start_valid" -eq 1 ] &&
       [ "$gpud_start_seconds" -ge 0 ] && [ "$gpud_start_seconds" -le 15 ]; then
        printf 'GPU startup elapsed_ns=%s maximum_ns=15000000000 launch_seconds=%s maximum_seconds=15 display_checkins=%s expected=1 GPU_checkins=%s expected=1 alive=%s expected=1\n' \
            "$gpud_start_ns" "$gpud_start_seconds" "$gpud_start_display" "$gpud_start_gpu" "$gpud_start_alive"
        return 0
    fi
    if [ "$gpud_start_alive" -ne 1 ] || [ "$gpud_start_seconds" -lt 0 ] || [ "$gpud_start_seconds" -ge 15 ] ||
       [ "$gpud_start_display" -gt 1 ] || [ "$gpud_start_gpu" -gt 1 ] || [ "$gpud_start_records" -gt 1 ] ||
       { [ "$gpud_start_records" -eq 1 ] && [ "$gpud_start_valid" -ne 1 ]; }; then
        printf 'GPU startup FAIL elapsed_ns=%s maximum_ns=15000000000 launch_seconds=%s expected=0..15 display_checkins=%s expected=1 GPU_checkins=%s expected=1 timing_records=%s expected=1 alive=%s expected=1 log=%s\n' \
            "${gpud_start_ns:-missing}" "$gpud_start_seconds" "$gpud_start_display" "$gpud_start_gpu" "$gpud_start_records" "$gpud_start_alive" "$gpud_start_log" >&2
        return 2
    fi
    return 1
}
