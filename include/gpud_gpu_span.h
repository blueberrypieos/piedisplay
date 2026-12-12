/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_GPU_SPAN_H
#define GPUD_GPU_SPAN_H
#include "gpud_gpu_memory.h"
struct gpud_gpu_span_failure {
    unsigned long long offset,bus,length,expected_bus,available;
    unsigned int segment;
};
struct gpud_gpu_span_cursor {
    unsigned long long offset;
    unsigned int segment;
};
static inline int gpud_gpu_span_check_cursor(const struct gpud_gpu_segment *segments,unsigned int count,
    unsigned long long total,unsigned long long offset,unsigned long long bus,unsigned long long length,
    struct gpud_gpu_span_failure *failure,struct gpud_gpu_span_cursor *cursor)
{
    if (failure) *failure=(struct gpud_gpu_span_failure){offset,bus,length,~0ULL,offset<=total?total-offset:0,0};
    if (!segments || !count || !length || (offset&4095) || (bus&4095) || (length&4095) ||
        offset>total || length>total-offset || bus>=(1ULL<<36) || length>(1ULL<<36)-bus) return 0;
    unsigned int first=0;
    unsigned long long prefix=0;
    if (cursor && cursor->segment<count && cursor->offset<=offset) {
        first=cursor->segment; prefix=cursor->offset; offset-=prefix;
    }
    for (unsigned int i=first;i<count;i++) {
        if (failure) *failure=(struct gpud_gpu_span_failure){offset,bus,length,segments[i].bus,segments[i].length,i};
        if (!segments[i].length || (segments[i].bus&4095) || (segments[i].length&4095) ||
            segments[i].bus>=(1ULL<<36) || segments[i].length>(1ULL<<36)-segments[i].bus) return 0;
        if (offset>=segments[i].length) { offset-=segments[i].length; prefix+=segments[i].length; continue; }
        if (cursor) *cursor=(struct gpud_gpu_span_cursor){prefix,i};
        if (failure) *failure=(struct gpud_gpu_span_failure){offset,bus,length,segments[i].bus+offset,segments[i].length-offset,i};
        if (segments[i].bus+offset!=bus) return 0;
        unsigned long long part=segments[i].length-offset;
        if (part>=length) return 1;
        bus+=part; length-=part; offset=0; prefix+=segments[i].length;
    }
    if (failure) *failure=(struct gpud_gpu_span_failure){offset,bus,length,~0ULL,0,count};
    return 0;
}
static inline int gpud_gpu_span_check(const struct gpud_gpu_segment *segments,unsigned int count,
    unsigned long long total,unsigned long long offset,unsigned long long bus,unsigned long long length,
    struct gpud_gpu_span_failure *failure)
{
    return gpud_gpu_span_check_cursor(segments,count,total,offset,bus,length,failure,0);
}
static inline int gpud_gpu_span_matches(const struct gpud_gpu_segment *segments,unsigned int count,
    unsigned long long total,unsigned long long offset,unsigned long long bus,unsigned long long length)
{
    return gpud_gpu_span_check(segments,count,total,offset,bus,length,0);
}
#endif
