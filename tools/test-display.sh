#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause
# Copyright (c) 2026 The Blueberry Pie OS Authors
# Usage: test-display.sh SOURCE_DIR ARTIFACT_DIR [TEST_DIR], as root on PIE.
set -eu
if [ "$#" -lt 2 ] || [ "$#" -gt 3 ]; then exit 64; fi
[ "$(id -u)" -eq 0 ] || exit 77
[ -f "$1/include/pie/gpud_display.h" ] || exit 64
gpud_artifacts=$2
gpud_logs=${3:-"$HOME/.config/pie/gpud-test"}
mkdir -p "$gpud_logs"
gpud_daemon=${GPUD_DAEMON:-$gpud_artifacts/pie-gpud}
[ -x "$gpud_daemon" ] || gpud_daemon=/usr/sbin/pie-gpud
gpud_client=$gpud_artifacts/pie-gpud-displaytest
gpud_daemon_pid=
gpud_client_pid=
cleanup()
{
    if [ -n "$gpud_client_pid" ]; then kill -TERM "$gpud_client_pid" 2>/dev/null || :; wait "$gpud_client_pid" || :; fi
    if [ -n "$gpud_daemon_pid" ]; then kill -TERM "$gpud_daemon_pid" 2>/dev/null || :; wait "$gpud_daemon_pid" || :; fi
}
trap cleanup 0
trap 'exit 1' 1 2 15
if [ "${GPUD_USE_RUNNING:-0}" != 1 ]; then
    "$gpud_daemon" run < /dev/null > "$gpud_logs/daemon.log" 2>&1 &
    gpud_daemon_pid=$!
fi
gpud_attempt=0
until "$gpud_client" info > "$gpud_logs/info.log" 2>&1; do
    gpud_attempt=$((gpud_attempt + 1))
    [ "$gpud_attempt" -lt 15 ] || { cat "$gpud_logs/info.log"; exit 1; }
    sleep 1
done
"$gpud_client" protocol > "$gpud_logs/protocol.log" 2>&1
"$gpud_client" flip 10 > "$gpud_logs/flip.log" 2>&1
"$gpud_client" --fences 2 > "$gpud_logs/fences.log" 2>&1
"$gpud_client" --overlay --direct --hud --seconds 10 > "$gpud_logs/hud.log" 2>&1
"$gpud_client" --hold 30 > "$gpud_logs/owner.log" 2>&1 &
gpud_client_pid=$!
gpud_attempt=0
until grep -q '^holding display' "$gpud_logs/owner.log"; do
    gpud_attempt=$((gpud_attempt + 1))
    [ "$gpud_attempt" -lt 15 ] || { cat "$gpud_logs/owner.log"; exit 1; }
    sleep 1
done
kill -TERM "$gpud_client_pid"
wait "$gpud_client_pid" || :
gpud_client_pid=
"$gpud_client" flip 2 > "$gpud_logs/after-owner-death.log" 2>&1
if [ "${GPUD_ACCEPTANCE:-0}" = 1 ]; then "$gpud_client" --acceptance > "$gpud_logs/acceptance.log" 2>&1; fi
printf 'display version 1 fixture: passed logs=%s\n' "$gpud_logs"
