/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include <IOSurface/IOSurfaceTimeline.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "gpud_timeline.h"
#include "gpud_loop.h"
#include "gpud_gpu_backend.h"
#include "pie/gpud_gpu.h"
_Static_assert(GPUD_TIMELINE_MAX_POINTS==GPUD_GPU_MAX_FENCES,"timeline count boundary");
_Static_assert(GPUD_TIMELINE_DISPLAY_RESERVE<GPUD_TIMELINE_MAX_REFS,"display reference reserve");
_Static_assert(GPUD_GPU_MAX_TIMELINE_REFS<=GPUD_TIMELINE_GPU_MAX_REFS,"session reference boundary");
struct timeline_account {
    struct timeline_account *next;
    unsigned long long session;
    unsigned int references;
};
struct promised_point {
    struct promised_point *next;
    IOSurfaceTimelineRef timeline;
    unsigned int identity;
    unsigned long long value;
    int linked,done,failed;
    unsigned int attempts;
    struct timeline_account *account;
};
struct timeline_set {
    struct timeline_set *next;
    unsigned long long session;
    int failed,listed;
    unsigned int signalled;
    IOSurfaceTimelineRef inputs[GPUD_TIMELINE_MAX_POINTS];
    unsigned long long values[GPUD_TIMELINE_MAX_POINTS];
    struct promised_point *outputs[GPUD_TIMELINE_MAX_POINTS];
    unsigned int in_count,out_count;
    unsigned int notify_port;
    unsigned long long cookies[GPUD_TIMELINE_MAX_POINTS];
    struct timeline_account *account;
};
static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static struct promised_point *promises;
static struct timeline_account *accounts;
static struct timeline_set *live;
static unsigned int references;
static unsigned int gpu_references;
static unsigned long long next_cookie;
unsigned int gpud_timelines_refs(void)
{
    pthread_mutex_lock(&lock);
    unsigned int count=references;
    pthread_mutex_unlock(&lock);
    return count;
}
static int timeline_lookup(unsigned int port,IOSurfaceTimelineRef *timeline)
{
    kern_return_t error=IOSurfaceTimelineLookupFromMachPortWithError(port,timeline);
    if (!error && *timeline) return 0;
    return error==kIOReturnNoMemory?-ENOMEM:error==kIOReturnNoResources?-ENOSPC:-EINVAL;
}
static int reserve_references(unsigned long long session,unsigned int count,struct timeline_account **result)
{
    struct timeline_account *account=NULL;
    if (count>GPUD_TIMELINE_MAX_REFS-references) return -ENOSPC;
    if (session) {
        if (count>GPUD_TIMELINE_GPU_MAX_REFS-gpu_references) return -ENOSPC;
        for (account=accounts;account;account=account->next) if (account->session==session) break;
        if (count>GPUD_GPU_MAX_TIMELINE_REFS-(account?account->references:0)) return -ENOSPC;
        if (!account) {
            account=calloc(1,sizeof(*account));
            if (!account) return -ENOMEM;
            account->session=session; account->next=accounts; accounts=account;
        }
        account->references+=count;
        gpu_references+=count;
    }
    references+=count;
    *result=account;
    return 0;
}
static void release_reference(struct timeline_account *account)
{
    references--;
    if (!account) return;
    gpu_references--;
    if (--account->references) return;
    struct timeline_account **p=&accounts;
    while (*p!=account) p=&(*p)->next;
    *p=account->next;
    free(account);
}
static int retained;
static int flush_points(int retry)
{
    struct promised_point **p=&promises;
    int failed=0;
    retained=0;
    while (*p) {
        struct promised_point *point=*p;
        int blocked=0;
        for (struct promised_point *earlier=promises;earlier!=point;earlier=earlier->next)
            if (earlier->identity==point->identity) { blocked=1; break; }
        if (!point->done || blocked) { p=&point->next; continue; }
        kern_return_t error=point->failed?IOSurfaceTimelineFail(point->timeline,point->value):
            IOSurfaceTimelineSignal(point->timeline,point->value);
        if (error) {
            fprintf(stderr,"pie-gpud: timeline %s id=%u value=%llu result=%#x expected=0; point retained\n",
                point->failed?"fail":"signal",point->identity,point->value,error);
            retained=1;
            if (!point->attempts || retry) point->attempts++;
            if (!retry) failed=-EIO;
            else if (point->attempts>GPUD_TIMELINE_RETRY_ROUNDS) {
                fprintf(stderr,"pie-gpud: timeline id=%u value=%llu unresolved after %u retries\n",
                    point->identity,point->value,point->attempts-1);
                failed=-EIO;
            }
            p=&point->next; continue;
        }
        *p=point->next;
        CFRelease(point->timeline);
        release_reference(point->account);
        free(point);
    }
    return failed;
}
int gpud_timelines_poll(void)
{
    pthread_mutex_lock(&lock);
    int error=flush_points(0);
    pthread_mutex_unlock(&lock);
    return error;
}
int gpud_timelines_retry(void)
{
    pthread_mutex_lock(&lock);
    int error=retained?flush_points(1):0;
    pthread_mutex_unlock(&lock);
    return error;
}
static int finish_locked(struct timeline_set *set)
{
    unsigned int outputs=0;
    int failed=0;
    if (set->listed) {
        struct timeline_set **p=&live;
        while (*p!=set) p=&(*p)->next;
        *p=set->next;
    }
    for (unsigned int i=0;i<set->in_count;i++) {
        if (set->cookies[i]) {
            Boolean cancelled=0;
            kern_return_t error=IOSurfaceTimelineCancelNotify(set->inputs[i],set->notify_port,set->cookies[i],&cancelled);
            if (error) {
                fprintf(stderr,"pie-gpud: timeline cancel result=%#x expected=0\n",error);
                failed=-EIO;
            }
        }
        if (set->inputs[i]) CFRelease(set->inputs[i]);
        release_reference(set->account);
    }
    for (unsigned int i=0;i<set->out_count;i++) {
        struct promised_point *point=set->outputs[i];
        if (point && point->linked) { point->failed=!!set->failed; point->done=1; outputs++; continue; }
        if (point) { if (point->timeline) CFRelease(point->timeline); free(point); }
        release_reference(set->account);
    }
    free(set);
    int flushed=outputs?flush_points(0):0;
    return failed?failed:flushed;
}
static int gpu_fault(void)
{
    int error=gpud_gpu_device_error();
    return error?error:gpud_device_error(GPUD_DEVICE_GPU);
}
static int end_set(struct timeline_set *set,int error)
{
    if (!set) return error;
    int fault=set->session?gpu_fault():0;
    pthread_mutex_lock(&lock);
    if (!set->failed) set->failed=error?error:fault;
    int failed=set->failed;
    int resolved=finish_locked(set);
    pthread_mutex_unlock(&lock);
    return resolved?resolved:failed;
}
int gpud_timelines_finish(void *handle)
{
    return end_set(handle,0);
}
int gpud_timelines_fail(void *handle,int error)
{
    return end_set(handle,error<0?error:-ECANCELED);
}
void gpud_timelines_cancel_session(unsigned long long session,int error)
{
    if (!session) return;
    pthread_mutex_lock(&lock);
    for (struct timeline_set *set=live;set;set=set->next)
        if (set->session==session && !set->failed) set->failed=error<0?error:-ECANCELED;
    pthread_mutex_unlock(&lock);
}
static int reservation;
static int reserve_error(kern_return_t error)
{
    if (error!=kIOReturnUnsupported) return error==kIOReturnNoResources?-ENOSPC:error==kIOReturnNoMemory?-ENOMEM:-EIO;
    if (reservation>=0)
        fprintf(stderr,"pie-gpud: the loaded IOSurface kernel extension lacks timeline reservation; "
            "output points are refused until a reboot loads pieosurface 4\n");
    reservation=-1;
    return -ENOTSUP;
}
static int output_order(const struct promised_point *point,int reserve)
{
    IOSurfaceTimelineRef timeline=point->timeline;
    unsigned long long ours=0;
    for (const struct promised_point *p=promises;p;p=p->next)
        if (p->identity==point->identity && p->value>ours) ours=p->value;
    if (reservation<0) return -ENOTSUP;
    for (unsigned int attempt=0;attempt<GPUD_TIMELINE_RESERVE_ATTEMPTS;attempt++) {
        uint64_t reached=0,pending=0;
        kern_return_t error=IOSurfaceTimelinePIEGetValues(timeline,&reached,&pending,NULL);
        if (error) return error==kIOReturnUnsupported?reserve_error(error):-EAGAIN;
        unsigned long long top=pending>reached?pending:reached;
        if (ours>top) top=ours;
        if (point->value<=top) return -EINVAL;
        if (pending>reached && pending!=ours) return -EBUSY;
        if (!reserve && reservation) return 0;
        error=reserve?IOSurfaceTimelinePIEReserve(timeline,pending,reached,point->value):
            IOSurfaceTimelinePIEReserve(timeline,~0ULL,~0ULL,~0ULL);
        if (!error || error==kIOReturnBusy) reservation=1;
        if (!reserve && error==kIOReturnBusy) return 0;
        if (error!=kIOReturnBusy) return error?reserve_error(error):0;
    }
    return -EAGAIN;
}
static int create(unsigned long long session,const struct gpud_timeline_point *inputs,unsigned int in_count,
    const struct gpud_timeline_point *outputs,unsigned int out_count,void **result,int test_only)
{
    *result=NULL;
    if (in_count>GPUD_TIMELINE_MAX_POINTS || out_count>GPUD_TIMELINE_MAX_POINTS) return -E2BIG;
    if ((!inputs && in_count) || (!outputs && out_count)) return -EINVAL;
    if (!in_count && !out_count) return 0;
    struct timeline_set *set=calloc(1,sizeof(*set));
    if (!set) return -ENOMEM;
    pthread_mutex_lock(&lock);
    int error=reserve_references(session,in_count+out_count,&set->account);
    if (error) {
        pthread_mutex_unlock(&lock); free(set); return error;
    }
    set->in_count=in_count; set->out_count=out_count; set->session=session;
    set->notify_port=gpud_loop_timeline_port(session?GPUD_LOOP_GPU:GPUD_LOOP_DISPLAY);
    for (unsigned int i=0;i<in_count && !error;i++) {
        if (!inputs[i].port || !inputs[i].value) { error=-EINVAL; break; }
        error=timeline_lookup(inputs[i].port,&set->inputs[i]);
        if (!error) {
            set->values[i]=inputs[i].value;
            kern_return_t checked=IOSurfaceTimelineWait(set->inputs[i],inputs[i].value,kIOSurfaceTimelineWaitPending,0);
            if (checked==kIOReturnAborted) set->failed=-ECANCELED;
            else if (checked) error=checked==kIOReturnTimeout?-EBUSY:-EIO;
            if (!test_only && !error && !set->failed && set->notify_port && IOSurfaceTimelineGetValue(set->inputs[i])<inputs[i].value) {
                unsigned long long cookie=++next_cookie;
                if (!cookie) cookie=++next_cookie;
                kern_return_t armed=IOSurfaceTimelineNotify(set->inputs[i],inputs[i].value,set->notify_port,cookie);
                if (armed) error=armed==kIOReturnNoResources?-ENOSPC:-EIO;
                else set->cookies[i]=cookie;
            }
        }
    }
    for (unsigned int i=0;i<out_count && !error;i++) {
        if (!outputs[i].port || !outputs[i].value) { error=-EINVAL; break; }
        struct promised_point *point=calloc(1,sizeof(*point));
        if (!point) { error=-ENOMEM; break; }
        point->account=set->account;
        set->outputs[i]=point;
        error=timeline_lookup(outputs[i].port,&point->timeline);
        if (error) break;
        point->identity=IOSurfaceTimelineGetID(point->timeline);
        point->value=outputs[i].value;
        for (unsigned int j=0;j<i;j++)
            if (set->outputs[j]->identity==point->identity) error=-EINVAL;
        if (!error && (test_only || out_count>1)) error=output_order(point,0);
    }
    for (unsigned int i=0;!test_only && i<out_count && !error;i++) {
        struct promised_point *point=set->outputs[i];
        struct promised_point **tail=&promises;
        while (*tail) tail=&(*tail)->next;
        error=output_order(point,1);
        if (error) break;
        *tail=point; point->linked=1;
    }
    if (error || test_only) {
        if (error) set->failed=-ECANCELED;
        int resolved=finish_locked(set);
        pthread_mutex_unlock(&lock);
        return resolved?resolved:error;
    }
    set->listed=1; set->next=live; live=set;
    pthread_mutex_unlock(&lock);
    *result=set;
    return 0;
}
int gpud_timelines_create(const struct gpud_timeline_point *inputs,unsigned int in_count,
    const struct gpud_timeline_point *outputs,unsigned int out_count,void **result)
{
    return create(0,inputs,in_count,outputs,out_count,result,0);
}
int gpud_timelines_create_gpu(unsigned long long session,const struct gpud_timeline_point *inputs,unsigned int in_count,
    const struct gpud_timeline_point *outputs,unsigned int out_count,void **result)
{
    if (!session) { *result=NULL; return -EINVAL; }
    return create(session,inputs,in_count,outputs,out_count,result,0);
}
static int input_state(IOSurfaceTimelineRef timeline,unsigned long long value)
{
    if (IOSurfaceTimelineGetValue(timeline)>=value) return 1;
    kern_return_t error=IOSurfaceTimelineWait(timeline,value,0,0);
    return error==kIOReturnTimeout?0:error==kIOReturnAborted?-ECANCELED:error?-EIO:1;
}
static int ready_locked(struct timeline_set *set)
{
    int ready=1;
    for (unsigned int i=0;i<set->in_count && !set->failed;i++) {
        if (set->signalled&1U<<i) continue;
        int state=input_state(set->inputs[i],set->values[i]);
        if (state<0) set->failed=state;
        else if (state) set->signalled|=1U<<i;
        else ready=0;
    }
    return set->failed?set->failed:ready;
}
int gpud_timelines_ready(void *handle)
{
    if (!handle) return 1;
    pthread_mutex_lock(&lock);
    int ready=ready_locked(handle);
    pthread_mutex_unlock(&lock);
    return ready;
}
void gpud_timelines_discard(void *acquire,void *release,int error)
{
    struct timeline_set *output=release;
    pthread_mutex_lock(&lock);
    if (acquire) finish_locked(acquire);
    if (output) {
        if (!output->failed) output->failed=error<0?error:-ECANCELED;
        finish_locked(output);
    }
    pthread_mutex_unlock(&lock);
}

int gpud_timelines_check(const struct gpud_timeline_point *inputs,unsigned int in_count,
    const struct gpud_timeline_point *outputs,unsigned int out_count)
{
    void *unused=NULL;
    return create(0,inputs,in_count,outputs,out_count,&unused,1);
}
