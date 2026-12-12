#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause
# Copyright (c) 2026 The Blueberry Pie OS Authors
# Usage: test-services.sh ARTIFACT_DIR connected|headless|headless-pi500 TEST_DIR, as root on PIE.
set -eu
if [ "$#" -ne 3 ]; then
    printf 'arguments=%s expected=3; usage: test-services.sh ARTIFACT_DIR connected|headless|headless-pi500 TEST_DIR\n' "$#" >&2
    exit 64
fi
gpud_uid=$(id -u)
[ "$gpud_uid" -eq 0 ] || { printf 'uid=%s expected=0\n' "$gpud_uid" >&2; exit 77; }
gpud_artifacts=$1
gpud_layout=$2
case "$gpud_layout" in connected|headless|headless-pi500) ;; *) printf 'layout=%s expected=connected|headless|headless-pi500\n' "$gpud_layout" >&2; exit 64 ;; esac
. "$(dirname "$0")/service-startup.sh"
gpud_test_dir=$3
[ -n "$gpud_test_dir" ] || { printf 'test_directory bytes=0 expected>0\n' >&2; exit 64; }
[ ! -e "$gpud_test_dir" ] || { printf 'test_directory=%s exists=1 expected=0\n' "$gpud_test_dir" >&2; exit 64; }
DYLD_FRAMEWORK_PATH=${DYLD_FRAMEWORK_PATH:-/System/Library/Frameworks}
export DYLD_FRAMEWORK_PATH
gpud_daemon_binary=${GPUD_DAEMON:-$gpud_artifacts/pie-gpud}
if [ ! -x "$gpud_daemon_binary" ] && [ -z "${GPUD_DAEMON:-}" ]; then gpud_daemon_binary=/usr/sbin/pie-gpud; fi
for gpud_binary in "$gpud_daemon_binary" "$gpud_artifacts/pie-gpud-displaytest" "$gpud_artifacts/pie-gpud-gputest"; do
    [ -x "$gpud_binary" ] || { printf 'binary=%s executable=0 expected=1\n' "$gpud_binary" >&2; exit 64; }
done
gpud_daemon_pid=
gpud_phase=
gpud_command=0
stop_daemon()
{
    [ -n "$gpud_daemon_pid" ] || return 0
    kill -TERM "$gpud_daemon_pid" 2>/dev/null || true
    gpud_wait=0
    while kill -0 "$gpud_daemon_pid" 2>/dev/null && [ "$gpud_wait" -lt 10 ]; do
        sleep 1
        gpud_wait=$((gpud_wait + 1))
    done
    gpud_timed_out=0
    if kill -0 "$gpud_daemon_pid" 2>/dev/null; then
        gpud_timed_out=1
        kill -KILL "$gpud_daemon_pid" 2>/dev/null || true
    fi
    gpud_status=0
    wait "$gpud_daemon_pid" || gpud_status=$?
    printf 'phase=%s daemon_pid=%s status=%s expected=0 shutdown_timeout=%s expected=0\n' "$gpud_phase" "$gpud_daemon_pid" "$gpud_status" "$gpud_timed_out"
    gpud_daemon_pid=
    gpud_flip_timeouts=$(grep -c 'flip_done timed out' "$gpud_daemon_log" || true)
    gpud_skipped_power=$(grep -c 'V3D power .*rpc=skipped' "$gpud_daemon_log" || true)
    printf 'phase=%s flip_timeouts=%s expected=0 skipped_power_calls=%s expected=0\n' "$gpud_phase" "$gpud_flip_timeouts" "$gpud_skipped_power"
    if [ "$gpud_status" -ne 0 ] || [ "$gpud_timed_out" -ne 0 ] ||
       [ "$gpud_flip_timeouts" -ne 0 ] || [ "$gpud_skipped_power" -ne 0 ]; then cat "$gpud_daemon_log"; return 1; fi
    "$gpud_artifacts/pie-gpud-displaytest" absent
}
cleanup()
{
    gpud_result=$?
    trap - 0 HUP INT TERM
    stop_daemon || gpud_result=1
    printf 'services fixture result=%s expected=0 logs=%s\n' "$gpud_result" "$gpud_test_dir"
    exit "$gpud_result"
}
start_daemon()
{
    gpud_phase=$1
    shift
    gpud_daemon_log=$gpud_test_dir/$gpud_phase-daemon.log
    "$gpud_artifacts/pie-gpud-displaytest" absent
    : > "$gpud_daemon_log"
    gpud_launch_seconds=$(date +%s)
    "$gpud_daemon_binary" run "$@" < /dev/null > "$gpud_daemon_log" 2>&1 &
    gpud_daemon_pid=$!
    gpud_wait=0
    while :; do
        gpud_alive=0
        if kill -0 "$gpud_daemon_pid" 2>/dev/null; then gpud_alive=1; fi
        gpud_now_seconds=$(date +%s)
        gpud_elapsed_seconds=$((gpud_now_seconds - gpud_launch_seconds))
        gpud_start_status=0
        gpud_service_startup "$gpud_daemon_log" "$gpud_elapsed_seconds" "$gpud_alive" || gpud_start_status=$?
        if [ "$gpud_start_status" -eq 0 ]; then break; fi
        if [ "$gpud_start_status" -ne 1 ] || [ "$gpud_wait" -ge 15 ]; then
            cat "$gpud_daemon_log"
            printf 'phase=%s startup_result=%s expected=0 poll_seconds=%s maximum=15\n' "$gpud_phase" "$gpud_start_status" "$gpud_wait" >&2
            return 1
        fi
        sleep 1
        gpud_wait=$((gpud_wait + 1))
    done
    printf 'phase=%s layout=%s startup_result=0 expected=0\n' "$gpud_phase" "$gpud_layout"
    if [ "$gpud_layout" = headless-pi500 ]; then
        client "$gpud_artifacts/pie-gpud-gputest" stats
        gpud_test_soc=$(sed -n 's/^gputest: stats .*soc=\([0-9]*\).*/\1/p' "$gpud_client_log")
        printf 'phase=%s SoC=%s expected=2712\n' "$gpud_phase" "${gpud_test_soc:-missing}"
        [ "$gpud_test_soc" = 2712 ] || return 1
    fi
}
client()
{
    gpud_command=$((gpud_command + 1))
    gpud_client_log=$gpud_test_dir/$gpud_phase-client-$gpud_command.log
    gpud_client_status=0
    "$@" > "$gpud_client_log" 2>&1 || gpud_client_status=$?
    cat "$gpud_client_log"
    printf 'phase=%s command=%s status=%s expected=0\n' "$gpud_phase" "$*" "$gpud_client_status"
    [ "$gpud_client_status" -eq 0 ]
}
display()
{
    if [ "$gpud_layout" != connected ]; then
        client "$gpud_artifacts/pie-gpud-displaytest" headless
    else
        client "$gpud_artifacts/pie-gpud-displaytest" info
        gpud_display_available=$(grep -c '^Hello .*available=1' "$gpud_client_log" || true)
        printf 'phase=%s display_available=%s expected=1\n' "$gpud_phase" "$gpud_display_available"
        [ "$gpud_display_available" -eq 1 ] || return 1
        if grep -q '^Hello .*recovery=1' "$gpud_client_log"; then
            client "$gpud_artifacts/pie-gpud-displaytest" flip 2
        fi
    fi
}
mkdir -p "$gpud_test_dir"
printf 'services fixture logs=%s\n' "$gpud_test_dir"
trap cleanup 0
trap 'exit 1' HUP INT TERM
start_daemon normal
if [ "$gpud_layout" = headless-pi500 ]; then client "$gpud_artifacts/pie-gpud-gputest" protocol; fi
display
client "$gpud_artifacts/pie-gpud-gputest" jobs 2 2
stop_daemon
start_daemon display-unavailable --disable-display
if [ "$gpud_layout" = headless-pi500 ]; then client "$gpud_artifacts/pie-gpud-gputest" protocol; fi
client "$gpud_artifacts/pie-gpud-displaytest" unavailable
client "$gpud_artifacts/pie-gpud-gputest" jobs 2 2
stop_daemon
start_daemon GPU-unavailable --disable-gpu
client "$gpud_artifacts/pie-gpud-gputest" unavailable
display
stop_daemon
start_daemon repeat
if [ "$gpud_layout" = headless-pi500 ]; then client "$gpud_artifacts/pie-gpud-gputest" protocol; fi
display
client "$gpud_artifacts/pie-gpud-gputest" jobs 2 2
stop_daemon
