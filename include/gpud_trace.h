/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_TRACE_H
#define GPUD_TRACE_H
#define GPUD_TRACE_RING_RECORDS 256u
#define GPUD_TRACE_RECORD_BYTES 256u
#ifndef GPUD_TRACE_LOG_BYTES
#define GPUD_TRACE_LOG_BYTES (16ULL * 1024 * 1024)
#endif
#ifndef GPUD_TRACE_KEEP_RUNS
#define GPUD_TRACE_KEEP_RUNS 4u
#endif
#define GPUD_TRACE_SCAN_RUNS 256u
int gpud_trace_open(void);
int gpud_trace_close(void);

void gpud_phase(const char *phase, unsigned long long object, long long value);
#endif
