/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_PANFROST_JOBS_H
#define GPUD_PANFROST_JOBS_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>
static inline int panfrost_write_chain(uint32_t product,uint32_t *words,size_t bytes,uint64_t chain,uint64_t destination,uint32_t first,uint32_t second)
{
    unsigned int wide=(product>>12)<9;
    unsigned int stride=wide?64U:128U;
    unsigned int length=2U*stride;
    if (!words || bytes<length || !chain || (chain&(stride-1)) ||
        chain>UINT64_MAX-length || !destination || (destination&3) || destination>UINT64_MAX-12) return 0;
    memset(words,0,length);
    for (unsigned int i=0;i<2;i++) {
        uint32_t *job=words+i*(stride/sizeof(*words));
        uint64_t next=i?0:chain+stride,address=destination+i*4;
        job[4]=((i+1)<<16)|(2U<<1)|wide;
        job[5]=i;
        job[6]=(uint32_t)next; job[7]=(uint32_t)(next>>32);
        job[8]=(uint32_t)address; job[9]=(uint32_t)(address>>32);
        job[10]=6;
        job[12]=i?second:first;
    }
    return 1;
}
#endif
