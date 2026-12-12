/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_DISPLAY_METRICS_H
#define GPUD_DISPLAY_METRICS_H
#include <stdint.h>
#include "pie/gpud_display.h"
static inline uint64_t gpud_display_sequence_misses(uint64_t previous,uint64_t sequence,unsigned int flags)
{
    return !(flags&GPUD_DISPLAY_PRESENT_COPY) && previous && sequence>previous && sequence-previous>1?sequence-previous-1:0;
}
static inline uint64_t gpud_display_latency_mean(const struct gpud_display_stats *first,const struct gpud_display_stats *last)
{
    if (last->presented<=first->presented || last->latch_latency_ns<first->latch_latency_ns) return 0;
    return (last->latch_latency_ns-first->latch_latency_ns)/(last->presented-first->presented);
}
#endif
