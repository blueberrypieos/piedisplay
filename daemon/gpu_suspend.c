/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <time.h>
#include "gpud_gpu_suspend.h"
#include "gpud_loop.h"
static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed=PTHREAD_COND_INITIALIZER;
static unsigned long long suspend_seq,handled_seq,resume_seq;
static unsigned int resume_flags;
void gpud_gpu_suspend_notify(unsigned int kind,unsigned long long sequence,unsigned int flags)
{
    pthread_mutex_lock(&lock);
    if (kind==GPUD_GPU_SUSPEND_NOTICE && sequence>suspend_seq) suspend_seq=sequence;
    else if (kind==GPUD_GPU_RESUME_NOTICE && sequence>=resume_seq) { resume_seq=sequence; resume_flags=flags; }
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&lock);
    fprintf(stderr,"pie-gpud: GPU %s notice sequence=%llu flags=%#x\n",
        kind==GPUD_GPU_SUSPEND_NOTICE?"suspend":"resume",sequence,flags);
    gpud_loop_wake(GPUD_LOOP_GPU,GPUD_WAKE_GPU);
}
void gpud_gpu_suspend_abandon(void)
{
    pthread_mutex_lock(&lock);
    if (resume_seq<suspend_seq) { resume_seq=suspend_seq; resume_flags=GPUD_GPU_RESUME_LOST; }
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&lock);
    gpud_loop_wake(GPUD_LOOP_GPU,GPUD_WAKE_GPU);
}
unsigned long long gpud_gpu_suspend_notices(void)
{
    pthread_mutex_lock(&lock);
    unsigned long long sequence=suspend_seq;
    pthread_mutex_unlock(&lock);
    return sequence;
}
int gpud_gpu_suspend_pending(void)
{
    pthread_mutex_lock(&lock);
    int pending=suspend_seq>handled_seq;
    pthread_mutex_unlock(&lock);
    return pending;
}
int gpud_gpu_suspend_step(const struct gpud_gpu_suspend_ops *ops)
{
    pthread_mutex_lock(&lock);
    if (suspend_seq<=handled_seq) { pthread_mutex_unlock(&lock); return 0; }
    unsigned long long sequence=suspend_seq;
    handled_seq=sequence;
    int late=resume_seq>=sequence;
    pthread_mutex_unlock(&lock);
    int quiesced=0;
    if (late) fprintf(stderr,"pie-gpud: GPU suspend sequence=%llu not quiesced: its resume came first\n",sequence);
    else {
        unsigned long long start=ops->now();
        quiesced=ops->quiesce(start+GPUD_GPU_SUSPEND_DRAIN_NS);
        int acked=ops->ack(sequence,quiesced!=0);
        fprintf(stderr,"pie-gpud: GPU suspend sequence=%llu quiesce=%d ack=%d elapsed_ns=%llu\n",
            sequence,quiesced,acked,ops->now()-start);
    }
    unsigned long long until=ops->now()+GPUD_GPU_RESUME_WAIT_NS;
    pthread_mutex_lock(&lock);
    while (resume_seq<sequence && ops->now()<until) {
        struct timespec slice;
        clock_gettime(CLOCK_REALTIME,&slice);
        slice.tv_nsec+=GPUD_GPU_RESUME_SLICE_NS;
        if (slice.tv_nsec>=1000000000L) { slice.tv_sec++; slice.tv_nsec-=1000000000L; }
        pthread_cond_timedwait(&changed,&lock,&slice);
    }
    int lost=resume_seq<sequence;
    if (lost) { resume_seq=sequence; resume_flags=GPUD_GPU_RESUME_LOST; }
    unsigned int flags=resume_flags;
    pthread_mutex_unlock(&lock);
    if (lost) fprintf(stderr,"pie-gpud: GPU suspend sequence=%llu got no resume within %llu ms; the GPU is lost\n",
        sequence,GPUD_GPU_RESUME_WAIT_NS/1000000ULL);
    int resumed=ops->resume(flags);
    fprintf(stderr,"pie-gpud: GPU resume sequence=%llu flags=%#x result=%d\n",sequence,flags,resumed);
    return quiesced && quiesced!=-EBUSY && quiesced!=-ETIMEDOUT?quiesced:resumed;
}
