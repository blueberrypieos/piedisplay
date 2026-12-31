/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */

static unsigned int release_refusals, release_display_refusals;
static unsigned long long release_total[4], release_period[4], release_reported_at;
enum { RELEASE_FREED, RELEASE_BATCHES, RELEASE_HELD, RELEASE_SLOW };
static unsigned int memory_release_batches;
static _Thread_local int memory_release_batch_active;
static uint64_t next_release_retry;
static _Thread_local int gpu_retire_wait;
unsigned int gpud_release_refusals(void) { return __atomic_load_n(&release_refusals,__ATOMIC_RELAXED); }
unsigned int gpud_release_display_refusals(void) { return __atomic_load_n(&release_display_refusals,__ATOMIC_RELAXED); }
static int gpu_power_off, gpu_mmu_disabled=1, retirement_error, gpu_powered_retirement;
#define RELEASE_RETRY_NS 1000000000ULL
#define DISPLAY_RETRY_NS 50000000ULL
#define RELEASE_SLOW_NS 10000000ULL
#define RELEASE_REPORT_NS 60000000000ULL
static pthread_mutex_t reach_lock=PTHREAD_MUTEX_INITIALIZER;
static const struct gpud_gpu_reach_ops *reach_ops;
static const void *reach_owner;
static int reach_ready, reach_untracked, mali_spaces;
static unsigned long long reach_sessions;
static void release_count_locked(unsigned int kind,unsigned long long count)
{
    release_total[kind]+=count;
    release_period[kind]+=count;
}
static void release_report_locked(void)
{
    uint64_t now=gpud_platform_uptime_ns();
    if (!release_reported_at) release_reported_at=now;
    if (now<release_reported_at || now-release_reported_at<RELEASE_REPORT_NS) return;
    if (release_period[RELEASE_FREED] || release_period[RELEASE_HELD] || release_period[RELEASE_SLOW])
        fprintf(stderr,"pie-gpud: releases in %llu s freed=%llu batches=%llu held_for_retirement=%llu slow=%llu\n",
            (unsigned long long)((now-release_reported_at)/1000000000ULL),release_period[RELEASE_FREED],
            release_period[RELEASE_BATCHES],release_period[RELEASE_HELD],release_period[RELEASE_SLOW]);
    memset(release_period,0,sizeof(release_period));
    release_reported_at=now;
}
void gpud_release_totals(unsigned long long *freed,unsigned long long *batches,unsigned long long *held,unsigned long long *slow)
{
    pthread_mutex_lock(&memory_lock);
    *freed=release_total[RELEASE_FREED]; *batches=release_total[RELEASE_BATCHES];
    *held=release_total[RELEASE_HELD]; *slow=release_total[RELEASE_SLOW];
    pthread_mutex_unlock(&memory_lock);
}
static void mali_spaces_set(int granted) { __atomic_store_n(&mali_spaces,granted,__ATOMIC_RELEASE); }
void gpud_gpu_reach_register(const struct gpud_gpu_reach_ops *ops)
{
    pthread_mutex_lock(&reach_lock);
    reach_ops=ops;
    reach_owner=gpud_thread_owner();
    __atomic_store_n(&reach_ready,ops!=NULL,__ATOMIC_RELEASE);
    pthread_mutex_unlock(&reach_lock);
}
void gpud_gpu_reach_map(void *memory,unsigned long long session,int delta)
{
    pthread_mutex_lock(&memory_lock);
    struct memory *m=memory_handle(memory);
    if (!m || !m->info.handle) {
        if (!reach_untracked) fprintf(stderr,"pie-gpud: GPU mapping of untracked memory; Mali releases name every live address space\n");
        reach_untracked=1;
    } else if (delta>0) {
        m->gpu_maps++;
        unsigned int i=0;
        while (i<m->reach_count && m->reach[i]!=session) i++;
        if (i==m->reach_count && i<GPUD_REACH_SESSIONS) m->reach[m->reach_count++]=session;
        else if (i==m->reach_count) m->reach_all=1;
    } else if (m->gpu_maps) {
        m->gpu_maps--;
        if (!m->gpu_maps && m->info.target==kPIEGfxTargetAdreno && m->deferred && !retirement_error) {
            memory_held(m,0);
            m->as_release=1;
            m->retry_at=0;
        }
    } else {
        fprintf(stderr,"pie-gpud: GPU unmap handle=%u without a mapping; Mali release names every live address space\n",m->info.handle);
        m->reach_all=1;
    }
    pthread_mutex_unlock(&memory_lock);
}
static int unmapped_locked(const struct memory *m)
{
    if (m->info.target==kPIEGfxTargetAdreno) return !m->gpu_maps && !retirement_error;
    return m->info.target==kPIEGfxTargetMali && !m->gpu_maps && !retirement_error &&
        __atomic_load_n(&mali_spaces,__ATOMIC_ACQUIRE) && __atomic_load_n(&reach_ready,__ATOMIC_ACQUIRE);
}
static int gpu_release_window_locked(void)
{
    return (gpu_power_off || gpu_powered_retirement) && gpu_mmu_disabled && !retirement_error;
}
static uint64_t display_retry_delay(unsigned int tries)
{
    uint64_t delay=DISPLAY_RETRY_NS<<(tries<5?tries:5);
    return delay<RELEASE_RETRY_NS?delay:RELEASE_RETRY_NS;
}
int gpud_gpu_retirement_error(void)
{
    return __atomic_load_n(&retirement_error,__ATOMIC_ACQUIRE);
}
void gpud_gpu_retirement_fail(int error)
{
    if (!error) return;
    pthread_mutex_lock(&memory_lock);
    if (!retirement_error) __atomic_store_n(&retirement_error,error,__ATOMIC_RELEASE);
    gpu_power_off=gpu_mmu_disabled=gpu_powered_retirement=0;
    pthread_mutex_unlock(&memory_lock);
    gpud_phase("gpu.retirement.failed",0,error);
}
static unsigned int gpu_release_calls;
static pthread_cond_t gpu_release_changed=PTHREAD_COND_INITIALIZER;
void gpud_gpu_power_begin(unsigned int operation)
{
    if (operation==3) return;
    pthread_mutex_lock(&memory_lock);
    gpu_power_off=gpu_powered_retirement=0;
    while (gpu_release_calls) {
        int error=pthread_cond_wait(&gpu_release_changed,&memory_lock);
        if (error) {
            fprintf(stderr,"pie-gpud: GPU release barrier wait=%d expected=0 active=%u\n",error,gpu_release_calls);
            gpud_platform_panic("pie-gpud: GPU release barrier wait failed");
        }
    }
    pthread_mutex_unlock(&memory_lock);
}
int gpud_gpu_power_end(unsigned int operation,int status)
{
    if (operation!=1 || status) return status;
    pthread_mutex_lock(&memory_lock);
    if (!gpu_mmu_disabled || retirement_error) {
        fprintf(stderr,"pie-gpud: GPU retirement MMU_disabled=%d expected=1 prior_error=%d expected=0 PowerOff_result=%d expected=0; backing retained\n",gpu_mmu_disabled,retirement_error,status);
        status=-EIO;
    } else gpu_power_off=1;
    pthread_mutex_unlock(&memory_lock);
    return status;
}
void gpud_gpu_mmu_active(void)
{
    gpud_gpu_power_begin(0);
    pthread_mutex_lock(&memory_lock);
    gpu_mmu_disabled=0;
    gpu_power_off=0;
    pthread_mutex_unlock(&memory_lock);
}
int gpud_gpu_retire_powered(unsigned int state)
{
    pthread_mutex_lock(&memory_lock);
    int error=0;
    if (state!=kPIEGfxOn || !gpu_mmu_disabled || retirement_error) {
        fprintf(stderr,"pie-gpud: powered retirement state=%u expected=%u MMU_disabled=%d expected=1 prior_error=%d expected=0; backing retained\n",
            state,kPIEGfxOn,gpu_mmu_disabled,retirement_error);
        error=-EIO;
    } else gpu_powered_retirement=1;
    pthread_mutex_unlock(&memory_lock);
    gpud_phase("gpu.powered.retirement",state,error);
    return error;
}
void gpud_gpu_mmu_disabled(void)
{
    pthread_mutex_lock(&memory_lock);
    gpu_mmu_disabled=1;
    pthread_mutex_unlock(&memory_lock);
}
int gpud_gpu_retirement_pending(void)
{
    int pending=0;
    uint64_t now=gpud_platform_uptime_ns();
    pthread_mutex_lock(&memory_lock);
    for (struct memory *m=deferred_memories;held_objects && m;m=m->pending_next)
        if (m->gpu_held && !m->releasing && m->retry_at<=now) { pending=1; break; }
    pthread_mutex_unlock(&memory_lock);
    return pending;
}
void gpud_gpu_retirement_held(unsigned int *objects,unsigned long long *bytes)
{
    pthread_mutex_lock(&memory_lock);
    *objects=held_objects;
    *bytes=held_bytes;
    pthread_mutex_unlock(&memory_lock);
}
void gpud_memory_budget(struct gpud_memory_budget *budget)
{
    gpud_gpu_account_budget(&budget->objects,&budget->bytes,&budget->object_limit,&budget->byte_limit);
}
struct retirement { void (*retired)(void *); void *context; const void *owner; };
static void retirement_call_locked(const struct retirement *r)
{
    if (!r->retired) return;
    pthread_mutex_unlock(&memory_lock);
    const void *prior=gpud_thread_owner_set(r->owner);
    r->retired(r->context);
    gpud_thread_owner_set(prior);
    pthread_mutex_lock(&memory_lock);
}
static void forget_memory_later(struct memory *m,struct retirement *later)
{
    if (m->identity && m->mapping_live && surface_unmap(m)) {
        m->info.handle=0;
        m->display_busy=m->as_release=0;
        defer_memory(m);
        m->retry_at=gpud_platform_uptime_ns()+RELEASE_RETRY_NS;
        return;
    }
    memory_unlink(m);
    free(m->segments);
    unsigned int surface=m->identity;
    uint32_t handle=m->info.handle;
    struct retirement retirement={m->retired,m->retired_context,m->retired_owner};
    gpud_gpu_device_uncharge(m->accounted);
    for (struct memory_charge *charge=m->charges,*next;charge;charge=next) {
        next=charge->next;
        gpud_gpu_budget_uncharge(charge->account,charge->bytes);
        gpud_gpu_budget_put(charge->account);
        free(charge);
    }
    free(m);
    if (later) *later=retirement;
    else retirement_call_locked(&retirement);
    if (surface) {
        pthread_mutex_unlock(&memory_lock);
        gpud_phase("memory.surface.drop.begin",handle,0);
        surface_drop(surface);
        gpud_phase("memory.surface.drop.end",handle,0);
        pthread_mutex_lock(&memory_lock);
    }
}
static void forget_memory(struct memory *m) { forget_memory_later(m,NULL); }
static int release_memory_ready_locked(struct memory *m,int batch)
{
    if (!m) return 0;
    if (m->native_retired<0) { defer_memory(m); m->retry_at=UINT64_MAX; return 0; }
    if (gpud_device_error(gpu_target(m->info.target)?GPUD_DEVICE_GPU:GPUD_DEVICE_DISPLAY)) {
        defer_memory(m); m->retry_at=UINT64_MAX; return 0;
    }
    if (m->maps) {
        fprintf(stderr,"pie-gpud: release maps=%u expected=0 handle=%u\n",m->maps,m->info.handle);
        gpud_platform_panic("pie-gpud: release has live mappings");
    }
    if (m->native_retired>0) return 1;
    if (m->kind == 2) {
        return 0;
    }
    if (m->info.handle) {
        if (m->releasing) {
            fprintf(stderr,"pie-gpud: duplicate release handle=%u releasing=%d expected=0\n",m->info.handle,m->releasing);
            gpud_platform_panic("pie-gpud: duplicate memory release");
        }
        m->as_release=unmapped_locked(m);
        if (m->as_release) {
            memory_held(m,0);
            if (batch) return 1;
            if (!m->deferred) { defer_memory(m); m->retry_at=0; m->busy_tries=0; }
            return 0;
        }
        if (m->gpu_maps && m->gpu_exposed && !m->gpu_held)
            fprintf(stderr,"pie-gpud: GPU release handle=%u mappings=%u expected=0; held until the GPU retires\n",m->info.handle,m->gpu_maps);
        int batch_required=gpud_v3d_stay_powered() && !gpu_retire_wait;
        int mapped=m->info.target==kPIEGfxTargetAdreno && m->gpu_maps;
        if (mapped || (m->gpu_exposed && !m->gpu_proved && (!gpu_release_window_locked() || batch_required))) {
            if (!m->gpu_held) {
                release_count_locked(RELEASE_HELD,1);
                gpud_phase("memory.release.held",m->info.handle,(gpu_power_off<<1)|gpu_mmu_disabled);
                m->retry_at=mapped?UINT64_MAX:0;
            }
            defer_memory(m); memory_held(m,1);
            return 0;
        }
    }
    return 1;
}
static int release_reply_valid(const PIEGfxReleaseMemoryBatchResults *results,size_t size,unsigned int count)
{
    int valid=size==sizeof(*results) && results->version==device_info.version &&
        results->size==size && results->count==count && !results->reserved;
    for (unsigned int i=0;i<kPIEGfxMaxReleaseMemoryBatch;i++) {
        kern_return_t result=results->results[i];
        unsigned int cause=results->causes[i];
        if (i<count) valid=valid && (!result || result==kIOReturnBusy || result==kIOReturnNotPermitted) &&
            (result==kIOReturnBusy)==(cause!=kPIEGfxReleaseCauseNone) && cause<kPIEGfxReleaseCauseCount;
        else valid=valid && !result && !cause;
    }
    return valid;
}
static void invalid_release_reply(const char *operation,const PIEGfxReleaseMemoryBatchResults *results,size_t size,unsigned int count)
{
    fprintf(stderr,"pie-gpud: %s bytes=%zu expected=%zu version=%u expected=%u size=%u count=%u expected=%u reserved=%u expected=0 causes=per-result; backing retained until connection cleanup\n",
        operation,size,sizeof(*results),results->version,device_info.version,results->size,results->count,count,results->reserved);
    gpud_platform_panic("pie-gpud: invalid batch release reply");
}
static kern_return_t release_one(struct memory *m,unsigned int *cause)
{
    PIEGfxReleaseMemoryBatchRequest request={.count=1};
    PIEGfxReleaseMemoryBatchResults results={0};
    request.handles[0]=m->info.handle;
    size_t size=sizeof(results);
    *cause=kPIEGfxReleaseCauseNone;
    kern_return_t error=IOConnectCallStructMethod(gpud_connection_for_target(m->info.target),kPIEGfxReleaseMemoryBatch,
        &request,sizeof(request),&results,&size);
    if (error) return error;
    if (!release_reply_valid(&results,size,1)) invalid_release_reply(m->kind==3?"ReleaseSurface":"FreeBuffer",&results,size,1);
    *cause=results.causes[0];
    return results.results[0];
}
static int finish_memory_release_locked(struct memory *m,kern_return_t error,const char *operation,unsigned int cause,struct retirement *later)
{
    int gpu_release=gpu_target(m->info.target);
    m->releasing=0;
    memory_held(m,0);
    if (error) {
        if (gpu_release) { gpu_release_calls--; pthread_cond_broadcast(&gpu_release_changed); }
        defer_memory(m);
        if (error!=kIOReturnBusy) {
            memory_held(m,m->gpu_exposed);
            m->retry_at=UINT64_MAX;
            return error;
        }
        int display=m->identity && gpud_display_holds_surface(m->identity);
        m->display_busy=display;
        m->gpu_proved=m->gpu_exposed && display && !m->as_release;
        memory_held(m,m->gpu_exposed && !m->gpu_proved && !m->as_release);
        uint64_t delay=display || m->as_release?display_retry_delay(m->busy_tries++):RELEASE_RETRY_NS;
        m->retry_at=gpud_platform_uptime_ns()+delay;
        fprintf(stderr,"pie-gpud: %s busy handle=%u result=%#x cause=%s display_held=%d address_space=%d gpu_proof=%d retry_ms=%llu; retained for a later release attempt\n",
            operation,m->info.handle,error,PIEGfxReleaseCauseName(cause),display,m->as_release,m->gpu_proved,(unsigned long long)(delay/1000000ULL));
        __atomic_add_fetch(&release_refusals,1,__ATOMIC_RELAXED);
        if (cause==kPIEGfxReleaseCauseDisplay) __atomic_add_fetch(&release_display_refusals,1,__ATOMIC_RELAXED);
        PIEGfxMemoryInfo retained=m->info;
        m->releasing=1;
        pthread_mutex_unlock(&memory_lock);
        trace_release_refusal(&retained);
        pthread_mutex_lock(&memory_lock);
        m->releasing=0;
        return 0;
    }
    forget_memory_later(m,later);
    if (gpu_release) { gpu_release_calls--; pthread_cond_broadcast(&gpu_release_changed); }
    return 0;
}
static void release_memory_locked(struct memory *m)
{
    if (!release_memory_ready_locked(m,0)) return;
    if (m->native_retired>0) { forget_memory(m); return; }
    if (m->info.handle) {
        m->releasing = 1;
        int gpu_release=gpu_target(m->info.target);
        if (gpu_release) gpu_release_calls++;
        uint64_t handle = m->info.handle;
        pthread_mutex_unlock(&memory_lock);
        int locked=0;
        if (gpu_target(m->info.target) && !gpu_retire_wait) locked=pthread_mutex_trylock(&scanout_lock);
        else pthread_mutex_lock(&scanout_lock);
        if (locked) {
            pthread_mutex_lock(&memory_lock);
            m->releasing=0;
            if (gpu_release) { gpu_release_calls--; pthread_cond_broadcast(&gpu_release_changed); }
            if (locked!=EBUSY) {
                fprintf(stderr,"pie-gpud: GPU release barrier handle=%llu result=%d expected=0|%d\n",
                    (unsigned long long)handle,locked,EBUSY);
                gpud_platform_panic("pie-gpud: GPU release barrier failed");
            }
            defer_memory(m);
            memory_held(m,m->gpu_exposed && !m->gpu_proved);
            m->retry_at=gpud_platform_uptime_ns()+RELEASE_RETRY_NS;
            fprintf(stderr,"pie-gpud: GPU release handle=%llu deferred by active display transaction; RPC not made, backing retained\n",
                (unsigned long long)handle);
            return;
        }
        uint64_t start = gpud_platform_uptime_ns();
        const char *operation = m->kind == 3 ? "ReleaseSurface" : "FreeBuffer";
        gpud_phase(m->kind==3?"rpc.surface.release.begin":"rpc.buffer.free.begin",handle,m->info.target);
        uint64_t rpc_start = gpud_platform_uptime_ns();
        unsigned int cause;
        kern_return_t error = release_one(m, &cause);
        uint64_t rpc_elapsed = gpud_platform_uptime_ns() - rpc_start;
        gpud_phase(m->kind==3?"rpc.surface.release.end":"rpc.buffer.free.end",handle,error);
        uint64_t elapsed = gpud_platform_uptime_ns() - start;
        pthread_mutex_unlock(&scanout_lock);
        pthread_mutex_lock(&memory_lock);
        if (elapsed>=RELEASE_SLOW_NS) release_count_locked(RELEASE_SLOW,1);
        if (!error) release_count_locked(RELEASE_FREED,1);
        if (error || elapsed>=RELEASE_SLOW_NS)
            fprintf(stderr, "pie-gpud: %s handle=%llu bus=%#llx allocation_bytes=%llu result=%#x expected=0 start_ns=%llu duration_ns=%llu rpc_ns=%llu overhead_ns=%llu\n",
                operation, (unsigned long long)handle, (unsigned long long)m->info.busAddress, (unsigned long long)m->info.length, error,
                (unsigned long long)start, (unsigned long long)elapsed,
                (unsigned long long)rpc_elapsed, (unsigned long long)(elapsed-rpc_elapsed));
        release_report_locked();
        struct retirement later={0};
        if (finish_memory_release_locked(m,error,operation,cause,&later)) {
            fprintf(stderr, "pie-gpud: %s handle=%llu result=%#x expected=0\n", operation, (unsigned long long)handle, error);
            gpud_platform_panic("pie-gpud: cannot free PIEGfx buffer");
        }
        retirement_call_locked(&later);
        return;
    }
    if (!m->identity) free(m->va);
    forget_memory(m);
}
unsigned int gpud_gpu_release_chunk(void)
{
    return kPIEGfxMaxReleaseMemoryBatch;
}
static unsigned int release_memory_batch_locked(struct memory *const *candidates,unsigned int count)
{
    PIEGfxReleaseMemoryBatchRequest request={0};
    PIEGfxReleaseMemoryBatchResults results={0};
    struct memory *objects[kPIEGfxMaxReleaseMemoryBatch];
    unsigned int gpu_calls=0;
    for (unsigned int i=0;i<count && request.count<kPIEGfxMaxReleaseMemoryBatch;i++) {
        struct memory *m=candidates[i];
        if (m) m->retire_mark=0;
        if (!m || !m->deferred || m->releasing || !release_memory_ready_locked(m,1)) continue;
        if (!m->info.handle || m->native_retired>0) {
            release_memory_locked(m);
            if (!request.count) return 0;
            break;
        }
        if (request.count && (gpu_target(m->info.target)!=gpu_target(objects[0]->info.target) ||
            m->as_release!=objects[0]->as_release || (m->as_release && m->info.target!=objects[0]->info.target))) continue;
        objects[request.count]=m;
        request.handles[request.count++]=m->info.handle;
        m->releasing=1;
        if (gpu_target(m->info.target)) gpu_calls++;
    }
    if (!request.count) return 0;
    int named=objects[0]->as_release && objects[0]->info.target==kPIEGfxTargetMali;
    PIEGfxReleaseMaliMemoryBatchRequest spaces={.version=kPIEGfxABIVersion,.size=sizeof(spaces),.count=request.count};
    unsigned long long reach[kPIEGfxMaxReleaseMemoryBatch][GPUD_REACH_SESSIONS];
    unsigned int reach_count[kPIEGfxMaxReleaseMemoryBatch];
    if (named) {
        memcpy(spaces.handles,request.handles,sizeof(spaces.handles));
        for (unsigned int i=0;i<request.count;i++) {
            struct memory *m=objects[i];
            reach_count[i]=m->reach_all || reach_untracked?~0U:m->reach_count;
            memcpy(reach[i],m->reach,sizeof(reach[i]));
        }
    }
    gpu_release_calls+=gpu_calls;
    memory_release_batches++;
    memory_release_batch_active=1;
    pthread_mutex_unlock(&memory_lock);
    int locked=0;
    if (gpu_calls && !gpu_retire_wait) locked=pthread_mutex_trylock(&scanout_lock);
    else pthread_mutex_lock(&scanout_lock);
    if (locked) {
        pthread_mutex_lock(&memory_lock);
        for (unsigned int i=0;i<request.count;i++) {
            struct memory *m=objects[i];
            m->releasing=0;
            defer_memory(m);
            memory_held(m,m->gpu_exposed && !m->gpu_proved && !m->as_release);
            m->retry_at=gpud_platform_uptime_ns()+(m->as_release?DISPLAY_RETRY_NS:RELEASE_RETRY_NS);
        }
        gpu_release_calls-=gpu_calls;
        memory_release_batches--;
        memory_release_batch_active=0;
        pthread_cond_broadcast(&gpu_release_changed);
        if (locked!=EBUSY) gpud_platform_panic("pie-gpud: batch release barrier failed");
        return request.count;
    }
    size_t size=sizeof(results);
    uint64_t start=gpud_platform_uptime_ns();
    gpud_phase("rpc.memory.batch.begin",request.count,named);
    uint64_t rpc_start=gpud_platform_uptime_ns();
    kern_return_t error;
    uint64_t as_lock_ns=0;
    if (named) {
        pthread_mutex_lock(&reach_lock);
        const struct gpud_gpu_reach_ops *ops=reach_ops;
        const void *prior=gpud_thread_owner_set(reach_owner);
        if (ops) ops->lock(ops->context);
        uint64_t as_locked=gpud_platform_uptime_ns();
        unsigned int all=ops?ops->slots(ops->context,NULL,0,1):0;
        for (unsigned int i=0;i<request.count;i++)
            spaces.addressSpaces[i]=!ops?0:reach_count[i]==~0U?all:reach_count[i]?ops->slots(ops->context,reach[i],reach_count[i],0):0;
        error=ops?IOConnectCallStructMethod(gpud_connection_for_target(objects[0]->info.target),kPIEGfxReleaseMaliMemoryBatch,
            &spaces,sizeof(spaces),&results,&size):kIOReturnNotReady;
        as_lock_ns=gpud_platform_uptime_ns()-as_locked;
        if (ops) ops->unlock(ops->context);
        gpud_thread_owner_set(prior);
        pthread_mutex_unlock(&reach_lock);
    } else {
        error=IOConnectCallStructMethod(gpud_connection_for_target(objects[0]->info.target),kPIEGfxReleaseMemoryBatch,
            &request,sizeof(request),&results,&size);
    }
    uint64_t rpc_elapsed=gpud_platform_uptime_ns()-rpc_start;
    gpud_phase("rpc.memory.batch.end",request.count,error);
    uint64_t elapsed=gpud_platform_uptime_ns()-start;
    pthread_mutex_unlock(&scanout_lock);
    pthread_mutex_lock(&memory_lock);
    const char *operation=named?"ReleaseMaliMemoryBatch":"ReleaseMemoryBatch";
    int refused=0;
    for (unsigned int i=0;!error && i<request.count && i<kPIEGfxMaxReleaseMemoryBatch;i++) if (results.results[i]) refused=1;
    release_count_locked(RELEASE_BATCHES,1);
    if (elapsed>=RELEASE_SLOW_NS) release_count_locked(RELEASE_SLOW,1);
    if (error || refused || elapsed>=RELEASE_SLOW_NS)
        fprintf(stderr,"pie-gpud: %s count=%u result=%#x expected=0 start_ns=%llu duration_ns=%llu rpc_ns=%llu overhead_ns=%llu as_lock_ns=%llu\n",
            operation,request.count,error,(unsigned long long)start,(unsigned long long)elapsed,
            (unsigned long long)rpc_elapsed,(unsigned long long)(elapsed-rpc_elapsed),(unsigned long long)as_lock_ns);
    if (named && error) {
        fprintf(stderr,"pie-gpud: %s result=%#x expected=0; Mali storage waits for the whole-device proof\n",operation,error);
        mali_spaces_set(0);
        for (unsigned int i=0;i<request.count;i++) {
            struct memory *m=objects[i];
            m->releasing=0; m->as_release=0; defer_memory(m);
            memory_held(m,m->gpu_exposed && !m->gpu_proved);
            m->retry_at=gpud_platform_uptime_ns()+RELEASE_RETRY_NS;
        }
        gpu_release_calls-=gpu_calls;
        memory_release_batches--;
        memory_release_batch_active=0;
        pthread_cond_broadcast(&gpu_release_changed);
        return request.count;
    }
    if (error || !release_reply_valid(&results,size,request.count)) invalid_release_reply(operation,&results,size,request.count);
    int failed=0;
    struct retirement later[kPIEGfxMaxReleaseMemoryBatch]={0};
    for (unsigned int i=0;i<request.count;i++) {
        struct memory *m=objects[i];
        kern_return_t result=results.results[i];
        if (result) fprintf(stderr,"pie-gpud: %s handle=%u space=%#x result=%#x expected=0\n",operation,m->info.handle,
            named?spaces.addressSpaces[i]:0U,result);
        else release_count_locked(RELEASE_FREED,1);
        if (finish_memory_release_locked(m,result,operation,results.causes[i],&later[i])) failed=1;
    }
    release_report_locked();
    if (failed) gpud_platform_panic("pie-gpud: batch release refused a non-console object");
    for (unsigned int i=0;i<request.count;i++) retirement_call_locked(&later[i]);
    memory_release_batches--;
    memory_release_batch_active=0;
    pthread_cond_broadcast(&gpu_release_changed);
    return request.count;
}
static void release_memory(struct memory *m)
{
    pthread_mutex_lock(&memory_lock);
    release_memory_locked(m);
    pthread_mutex_unlock(&memory_lock);
}
static unsigned long long retire_round;
static unsigned int drain_marked_locked(unsigned long long round,int role,unsigned int limit,int yield_requests)
{
    struct memory_walk walk;
    walk_begin(&walk,1);
    unsigned int attempts=0;
    while (walk.current) {
        struct memory *batch[kPIEGfxMaxReleaseMemoryBatch];
        unsigned int used=0;
        while (walk.current && used<limit) {
            struct memory *m=walk.current;
            walk.current=m->pending_next;
            if (m->retire_mark!=round || gpu_target(m->info.target)!=role) continue;
            batch[used++]=m;
            if (!m->info.handle || m->native_retired>0) break;
        }
        if (used) attempts+=release_memory_batch_locked(batch,used);
        if (yield_requests) break;
    }
    walk_end(&walk);
    return attempts;
}
void gpud_retire_buffers(void)
{
    pthread_mutex_lock(&memory_lock);
    if (memory_release_batches) { pthread_mutex_unlock(&memory_lock); return; }
    unsigned long long round=++retire_round;
    unsigned int count=0;
    for (struct memory *m=deferred_memories;m;m=m->pending_next)
        if (m->deferred && !m->releasing && count<kPIEGfxMaxMemoryObjects) { m->retire_mark=round; count++; }
    for (int role=0;role<2;role++)
        drain_marked_locked(round,role,kPIEGfxMaxReleaseMemoryBatch,0);
    pthread_mutex_unlock(&memory_lock);
}
static void gpu_retire_buffers(int due_only,unsigned int limit,int yield_requests)
{
    if (gpud_device_error(GPUD_DEVICE_GPU)) return;
    pthread_mutex_lock(&memory_lock);
    while (memory_release_batches) {
        if (yield_requests || memory_release_batch_active) { pthread_mutex_unlock(&memory_lock); return; }
        if (pthread_cond_wait(&gpu_release_changed,&memory_lock))
            gpud_platform_panic("pie-gpud: batch release wait failed");
    }
    uint64_t now=gpud_platform_uptime_ns();
    unsigned long long round=++retire_round;
    unsigned int count=0;
    unsigned int cap=yield_requests?limit:kPIEGfxMaxMemoryObjects;
    for (struct memory *m=deferred_memories;m && count<cap;m=m->pending_next)
        if (gpu_target(m->info.target) && !m->releasing && (!due_only || m->retry_at<=now)) {
            m->retire_mark=round;
            count++;
        }
    int prior=gpu_retire_wait;
    gpu_retire_wait=1;
    unsigned int chunk=yield_requests?limit:kPIEGfxMaxReleaseMemoryBatch;
    unsigned int attempts=count?drain_marked_locked(round,1,chunk,yield_requests):0;
    gpu_retire_wait=prior;
    pthread_mutex_unlock(&memory_lock);
    if (yield_requests) gpud_phase("gpu.collect.release.batch",attempts,limit);
}
void gpud_gpu_retire(unsigned int flags,unsigned int limit)
{
    if (flags==GPUD_GPU_RETIRE_DISPLAY) { gpud_retire_buffers(); return; }
    if (flags&~(GPUD_GPU_RETIRE_DUE|GPUD_GPU_RETIRE_YIELD)) return;
    unsigned int chunk=gpud_gpu_release_chunk();
    if (!limit) limit=flags&GPUD_GPU_RETIRE_YIELD?chunk:kPIEGfxMaxMemoryObjects;
    if ((flags&GPUD_GPU_RETIRE_YIELD) && limit>chunk) limit=chunk;
    gpu_retire_buffers((flags&GPUD_GPU_RETIRE_DUE)!=0,limit,(flags&GPUD_GPU_RETIRE_YIELD)!=0);
}
void gpud_gpu_memory_status(struct gpud_gpu_memory_status *status)
{
    struct gpud_memory_budget budget;
    unsigned int held;
    gpud_memory_budget(&budget);
    memset(status,0,sizeof(*status));
    status->objects=budget.objects; status->bytes=budget.bytes;
    status->object_limit=budget.object_limit; status->byte_limit=budget.byte_limit;
    gpud_gpu_retirement_held(&held,&status->held_bytes);
    status->held_objects=held;
    status->pending=(unsigned int)gpud_gpu_retirement_pending();
    status->batch=gpud_gpu_release_chunk();
}
void gpud_gpu_mmu(int active)
{
    if (active) gpud_gpu_mmu_active();
    else gpud_gpu_mmu_disabled();
}
static int retry_eligible_locked(const struct memory *m,uint64_t now,int paced)
{
    if (gpud_device_error(gpu_target(m->info.target)?GPUD_DEVICE_GPU:GPUD_DEVICE_DISPLAY) || !m->deferred || m->releasing ||
        m->retry_at>now || (m->gpu_held && !gpu_release_window_locked())) return 0;
    return m->display_busy || m->as_release || paced;
}
void gpud_retry_buffers(void)
{
    uint64_t now=gpud_platform_uptime_ns();
    pthread_mutex_lock(&memory_lock);
    if (memory_release_batches) { pthread_mutex_unlock(&memory_lock); return; }
    struct memory *oldest=NULL;
    int paced=now>=next_release_retry;
    for (struct memory *m=deferred_memories;m;m=m->pending_next)
        if (retry_eligible_locked(m,now,paced) && (!oldest || m->retry_at<oldest->retry_at)) {
            oldest=m;
            if (!m->retry_at) break;
        }
    if (oldest) {
        if (paced) next_release_retry=now+RELEASE_RETRY_NS;
        struct memory *handles[kPIEGfxMaxReleaseMemoryBatch];
        unsigned int count=0;
        handles[count++]=oldest;
        for (struct memory *m=deferred_memories;m && count<kPIEGfxMaxReleaseMemoryBatch;m=m->pending_next)
            if (m!=oldest && gpu_target(m->info.target)==gpu_target(oldest->info.target) && retry_eligible_locked(m,now,paced))
                handles[count++]=m;
        release_memory_batch_locked(handles,count);
    }
    pthread_mutex_unlock(&memory_lock);
}
static unsigned long long retry_deadline(unsigned long long monotonic,int display_only)
{
    uint64_t now=gpud_platform_uptime_ns(),deadline=UINT64_MAX;
    pthread_mutex_lock(&memory_lock);
    if (!memory_release_batches) for (struct memory *m=deferred_memories;m;m=m->pending_next) {
        if (gpud_device_error(gpu_target(m->info.target)?GPUD_DEVICE_GPU:GPUD_DEVICE_DISPLAY) || !m->deferred || m->releasing ||
            (m->gpu_held && !gpu_release_window_locked()) || (display_only && !m->display_busy && !m->as_release)) continue;
        uint64_t when=m->display_busy || m->as_release || m->retry_at>next_release_retry?m->retry_at:next_release_retry;
        if (when<deadline) deadline=when;
        if (!deadline) break;
    }
    pthread_mutex_unlock(&memory_lock);
    if (deadline==UINT64_MAX) return deadline;
    return deadline<=now?monotonic:monotonic+(deadline-now);
}
unsigned long long gpud_retry_deadline(unsigned long long monotonic) { return retry_deadline(monotonic,0); }
unsigned long long gpud_retry_display_deadline(unsigned long long monotonic) { return retry_deadline(monotonic,1); }
void gpud_release_display_retired(void)
{
    uint64_t now=gpud_platform_uptime_ns();
    unsigned int due=0;
    pthread_mutex_lock(&memory_lock);
    for (struct memory *m=deferred_memories;m;m=m->pending_next) {
        if (!m->display_busy || !m->deferred || m->releasing || m->retry_at<=now || gpud_display_holds_surface(m->identity)) continue;
        m->retry_at=now;
        due++;
    }
    pthread_mutex_unlock(&memory_lock);
    if (due) gpud_retry_soon();
}
