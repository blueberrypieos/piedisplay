/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_DISPLAY_ACCEPTANCE_H
#define GPUD_DISPLAY_ACCEPTANCE_H
#include <stdint.h>
#define GPUD_ACCEPTANCE_PERIOD 500000000ULL
#define GPUD_ACCEPTANCE_LATCH_LIMIT 750000000ULL
#define GPUD_ACCEPTANCE_WINDOW 10000000000ULL
struct gpud_display_acceptance {
    uint64_t started,phase_started,next_toggle,window_started;
    uint64_t base_swaps,base_failures,last_swaps,confirmed_swaps,window_swaps;
    unsigned int desired,pending,shown,hidden;
};
enum { GPUD_ACCEPTANCE_LATCH=-1,GPUD_ACCEPTANCE_FAILURE=-2,GPUD_ACCEPTANCE_RATE=-3,GPUD_ACCEPTANCE_DURATION=-4 };
static inline void gpud_acceptance_start(struct gpud_display_acceptance *a,uint64_t now,uint64_t swaps,uint64_t failures)
{
    *a=(struct gpud_display_acceptance){.started=now,.phase_started=now,.next_toggle=now+GPUD_ACCEPTANCE_PERIOD,
        .window_started=now,.base_swaps=swaps,.base_failures=failures,.last_swaps=swaps,
        .confirmed_swaps=swaps,.window_swaps=swaps,.desired=1,.pending=1};
}
static inline void gpud_acceptance_toggle(struct gpud_display_acceptance *a,uint64_t now)
{
    a->desired^=1U; a->pending=1; a->phase_started=now; a->next_toggle=now+GPUD_ACCEPTANCE_PERIOD;
}
static inline int gpud_acceptance_observe(struct gpud_display_acceptance *a,uint64_t now,uint64_t swaps,uint64_t failures,
    unsigned int enabled,unsigned int visible)
{
    if (swaps<a->last_swaps || failures!=a->base_failures) return GPUD_ACCEPTANCE_FAILURE;
    a->last_swaps=swaps;
    if (a->pending && swaps>a->confirmed_swaps && enabled==a->desired && !!visible==a->desired) {
        a->pending=0; a->confirmed_swaps=swaps;
        if (a->desired) a->shown++; else a->hidden++;
    }
    if (a->pending && now-a->phase_started>GPUD_ACCEPTANCE_LATCH_LIMIT) return GPUD_ACCEPTANCE_LATCH;
    if (now-a->window_started>=GPUD_ACCEPTANCE_WINDOW) {
        uint64_t expected=(now-a->window_started)/GPUD_ACCEPTANCE_PERIOD;
        if ((swaps-a->window_swaps)*10<expected*9) return GPUD_ACCEPTANCE_RATE;
        a->window_swaps=swaps; a->window_started=now;
    }
    return !a->pending && now>=a->next_toggle;
}
static inline int gpud_acceptance_finish(const struct gpud_display_acceptance *a,uint64_t now)
{
    if (now-a->started<600000000000ULL) return GPUD_ACCEPTANCE_DURATION;
    uint64_t expected=(now-a->started)/GPUD_ACCEPTANCE_PERIOD;
    if ((a->last_swaps-a->base_swaps)*10<expected*9) return GPUD_ACCEPTANCE_RATE;
    if (!a->shown || !a->hidden || (uint64_t)(a->shown+a->hidden)*10<expected*9) return GPUD_ACCEPTANCE_LATCH;
    return 0;
}
static inline const char *gpud_acceptance_reason(int result)
{
    switch (result) {
    case GPUD_ACCEPTANCE_LATCH: return "HUD visibility did not latch";
    case GPUD_ACCEPTANCE_FAILURE: return "HUD failure or counter regression";
    case GPUD_ACCEPTANCE_RATE: return "HUD swap rate below 1.8 Hz";
    case GPUD_ACCEPTANCE_DURATION: return "acceptance duration below 600 seconds";
    default: return "passed";
    }
}
#endif
