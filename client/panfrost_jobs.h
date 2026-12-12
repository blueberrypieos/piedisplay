/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_PANFROST_JOBS_H
#define GPUD_PANFROST_JOBS_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#define PANFROST_WRITE_CHAIN_BYTES 128U
static inline int panfrost_write_chain(uint32_t *words,size_t bytes,uint64_t chain,uint64_t destination,uint32_t first,uint32_t second)
{
    if (!words || bytes<PANFROST_WRITE_CHAIN_BYTES || !chain || (chain&63) ||
        chain>UINT64_MAX-PANFROST_WRITE_CHAIN_BYTES || !destination || (destination&3) || destination>UINT64_MAX-12) return 0;
    memset(words,0,PANFROST_WRITE_CHAIN_BYTES);
    for (unsigned int i=0;i<2;i++) {
        uint32_t *job=words+i*16;
        uint64_t next=i?0:chain+64,address=destination+i*4;
        job[4]=((i+1)<<16)|(2U<<1)|1;
        job[5]=i;
        job[6]=(uint32_t)next; job[7]=(uint32_t)(next>>32);
        job[8]=(uint32_t)address; job[9]=(uint32_t)(address>>32);
        job[10]=6;
        job[12]=i?second:first;
    }
    return 1;
}
#endif
