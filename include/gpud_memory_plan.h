/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_MEMORY_PLAN_H
#define GPUD_MEMORY_PLAN_H
#include <string.h>
#include "pie/gpud_gpu.h"
#define GPUD_MEMORY_MIB (1ULL<<20)
#define GPUD_MEMORY_GIB (1ULL<<30)
#define GPUD_MEMORY_LARGEST_TOTAL (4*GPUD_MEMORY_GIB)
struct gpud_memory_board {
    unsigned long long ram,pool,total_limit,program_limit,buffer_limit;
};
struct gpud_memory_plan {
    unsigned long long value[GPUD_GPU_MEMORY_ITEMS],minimum[GPUD_GPU_MEMORY_ITEMS],maximum[GPUD_GPU_MEMORY_ITEMS],reserve;
    unsigned int refused;
};
static inline unsigned long long gpud_memory_smaller(unsigned long long a,unsigned long long b) { return a<b?a:b; }
static inline unsigned long long gpud_memory_whole(unsigned long long bytes) { return bytes&~(GPUD_MEMORY_MIB-1); }
static inline unsigned long long gpud_memory_reserve(unsigned long long total,unsigned long long pool)
{
    return (pool?gpud_memory_smaller(pool/4,total/4):total/8)&~16383ULL;
}
static inline void gpud_memory_item(struct gpud_memory_plan *plan,unsigned int item,unsigned long long minimum,
    unsigned long long maximum,unsigned long long automatic,unsigned long long saved)
{
    plan->maximum[item]=maximum;
    plan->minimum[item]=gpud_memory_smaller(minimum,maximum);
    plan->value[item]=gpud_memory_smaller(automatic,maximum);
    if (!saved) return;
    if (saved<plan->minimum[item] || saved>maximum) plan->refused|=1U<<item;
    else plan->value[item]=saved;
}
static inline void gpud_memory_plan(const struct gpud_memory_board *board,const unsigned long long *saved,struct gpud_memory_plan *plan)
{
    static const struct { unsigned long long ram,total,buffer; } sizes[]={
        {3*GPUD_MEMORY_GIB/2,256*GPUD_MEMORY_MIB,160*GPUD_MEMORY_MIB},
        {3*GPUD_MEMORY_GIB,512*GPUD_MEMORY_MIB,192*GPUD_MEMORY_MIB},
        {6*GPUD_MEMORY_GIB,GPUD_MEMORY_GIB,384*GPUD_MEMORY_MIB},
        {~0ULL,2*GPUD_MEMORY_GIB,GPUD_MEMORY_GIB},
    };
    unsigned int size=0;
    while (board->ram>sizes[size].ram) size++;
    memset(plan,0,sizeof(*plan));
    unsigned long long total=gpud_memory_smaller(gpud_memory_smaller(board->ram/2,GPUD_MEMORY_LARGEST_TOTAL),board->total_limit);
    gpud_memory_item(plan,GPUD_GPU_MEMORY_TOTAL,128*GPUD_MEMORY_MIB,gpud_memory_whole(total),sizes[size].total,saved[GPUD_GPU_MEMORY_TOTAL]);
    total=plan->value[GPUD_GPU_MEMORY_TOTAL];
    plan->reserve=gpud_memory_reserve(total,board->pool);
    gpud_memory_item(plan,GPUD_GPU_MEMORY_PROGRAM,64*GPUD_MEMORY_MIB,
        gpud_memory_whole(gpud_memory_smaller(total-plan->reserve,board->program_limit)),
        gpud_memory_whole(total/4*3),saved[GPUD_GPU_MEMORY_PROGRAM]);
    gpud_memory_item(plan,GPUD_GPU_MEMORY_BUFFER,16*GPUD_MEMORY_MIB,
        gpud_memory_whole(gpud_memory_smaller(plan->value[GPUD_GPU_MEMORY_PROGRAM],board->buffer_limit)),
        sizes[size].buffer,saved[GPUD_GPU_MEMORY_BUFFER]);
}
static inline unsigned int gpud_memory_check(const struct gpud_memory_board *board,const unsigned long long *saved,
    unsigned int item,unsigned long long bytes,unsigned long long *limit)
{
    struct gpud_memory_plan before,after;
    unsigned long long next[GPUD_GPU_MEMORY_ITEMS];
    memcpy(next,saved,sizeof(next));
    next[item]=bytes;
    gpud_memory_plan(board,next,&after);
    if (bytes && bytes<after.minimum[item]) { *limit=after.minimum[item]; return GPUD_GPU_MEMORY_TOO_SMALL; }
    if (bytes>after.maximum[item]) {
        *limit=after.maximum[item];
        if (item==GPUD_GPU_MEMORY_TOTAL) return GPUD_GPU_MEMORY_ABOVE_DEVICE;
        next[GPUD_GPU_MEMORY_TOTAL]=after.maximum[GPUD_GPU_MEMORY_TOTAL];
        gpud_memory_plan(board,next,&after);
        unsigned long long largest=after.maximum[GPUD_GPU_MEMORY_PROGRAM];
        if (item==GPUD_GPU_MEMORY_BUFFER) largest=gpud_memory_whole(gpud_memory_smaller(largest,board->buffer_limit));
        if (bytes<=largest) return item==GPUD_GPU_MEMORY_PROGRAM?GPUD_GPU_MEMORY_ABOVE_TOTAL:GPUD_GPU_MEMORY_ABOVE_PROGRAM;
        *limit=largest;
        return GPUD_GPU_MEMORY_ABOVE_DEVICE;
    }
    gpud_memory_plan(board,saved,&before);
    unsigned int broken=after.refused&~before.refused&~(1U<<item);
    if (broken&(1U<<GPUD_GPU_MEMORY_PROGRAM)) { *limit=saved[GPUD_GPU_MEMORY_PROGRAM]; return GPUD_GPU_MEMORY_BELOW_PROGRAM; }
    if (broken&(1U<<GPUD_GPU_MEMORY_BUFFER)) { *limit=saved[GPUD_GPU_MEMORY_BUFFER]; return GPUD_GPU_MEMORY_BELOW_BUFFER; }
    *limit=0;
    return GPUD_GPU_MEMORY_ACCEPTED;
}
#endif
