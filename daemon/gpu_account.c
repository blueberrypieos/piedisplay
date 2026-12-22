/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include "gpud_gpu_account.h"
#include "gpud_memory_plan.h"
#include <pthread.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef GPUD_ACCOUNT_REPORT_NS
#define GPUD_ACCOUNT_REPORT_NS 60000000000ULL
#endif
#define GPU_PAGE_BYTES 16384ULL
struct class_allowance { unsigned long long physical,allocation,virtual; };
struct reservation { struct reservation *next; unsigned long long bytes; unsigned int count; };
struct gpud_gpu_account {
    unsigned int refs,class;
    unsigned long long committed,reserved;
    struct reservation *reservations;
};
static pthread_mutex_t account_lock=PTHREAD_MUTEX_INITIALIZER;
static struct class_allowance classes[3],overrides[3];
static struct gpud_memory_board board;
static struct gpud_memory_plan active;
static unsigned long long saved_memory[GPUD_GPU_MEMORY_ITEMS];
static unsigned long long device_used,device_limit;
static unsigned int device_objects,device_object_limit,live_budgets;
static unsigned long long shared_refusals[2],shared_period_start;
static unsigned long long account_now(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC,&now);
    return (unsigned long long)now.tv_sec*1000000000ULL+(unsigned long long)now.tv_nsec;
}
static int shared_exit_registered;
static void shared_report_locked(unsigned long long now,int final)
{
    if (!shared_refusals[0] && !shared_refusals[1]) return;
    if (!final && now-shared_period_start<GPUD_ACCOUNT_REPORT_NS) return;
    fprintf(stderr,"pie-gpud: GPU ENOSPC in %llu s shared_objects=%llu shared_connection_bytes=%llu\n",
        (now-shared_period_start)/1000000000ULL,shared_refusals[0],shared_refusals[1]);
    shared_refusals[0]=shared_refusals[1]=0;
}
void gpud_gpu_account_report(void)
{
    if (pthread_mutex_trylock(&account_lock)) return;
    shared_report_locked(account_now(),1);
    fflush(stderr);
    pthread_mutex_unlock(&account_lock);
}
static unsigned long long rounded(unsigned long long value) { return value&~(GPU_PAGE_BYTES-1); }
static unsigned long long smaller(unsigned long long a,unsigned long long b) { return a<b?a:b; }
static unsigned long long larger(unsigned long long a,unsigned long long b) { return a>b?a:b; }
static int read_allowances(const char *path)
{
    if (!path) return 0;
    FILE *file=fopen(path,"r");
    if (!file) return errno==ENOENT?0:-errno;
    char line[256]; unsigned int seen=0; int error=0;
    while (fgets(line,sizeof(line),file)) {
        char *text=line; while (*text==' ' || *text=='\t') text++;
        if (*text=='#' || *text=='\n' || !*text) continue;
        char name[32],tail; unsigned long long physical,allocation,virtual;
        if (sscanf(text,"%31[a-z] = %llu , %llu , %llu %c",name,&physical,&allocation,&virtual,&tail)!=4) { error=-EINVAL; break; }
        unsigned int index=!strcmp(name,"default")?0:!strcmp(name,"interactive")?1:!strcmp(name,"background")?2:3;
        if (index==3 || (seen&(1U<<index)) || physical<GPU_PAGE_BYTES || physical>device_limit || allocation<GPU_PAGE_BYTES || allocation>physical ||
            virtual<physical || virtual>((1ULL<<32)-(32ULL<<20)) || (physical|allocation|virtual)&(GPU_PAGE_BYTES-1)) { error=-EINVAL; break; }
        overrides[index]=(struct class_allowance){physical,allocation,virtual}; seen|=1U<<index;
    }
    if (ferror(file)) error=-EIO;
    if (fclose(file) && !error) error=-EIO;
    return error;
}
static void apply_locked(void)
{
    gpud_memory_plan(&board,saved_memory,&active);
    device_limit=active.value[GPUD_GPU_MEMORY_TOTAL]-active.reserve;
    for (unsigned int i=0;i<3;i++) {
        const struct class_allowance *own=&overrides[i];
        unsigned long long physical=active.value[GPUD_GPU_MEMORY_PROGRAM],allocation=active.value[GPUD_GPU_MEMORY_BUFFER];
        if (own->physical) {
            physical=smaller(physical,own->physical);
            allocation=smaller(allocation,own->allocation);
        } else if (i==GPUD_GPU_CLASS_BACKGROUND) {
            physical=rounded(physical/2);
            allocation=smaller(allocation,rounded(physical/2));
        }
        unsigned long long virtual=own->virtual?own->virtual:smaller(physical*8,(1ULL<<32)-(32ULL<<20));
        classes[i]=(struct class_allowance){physical,allocation,virtual};
    }
}
int gpud_gpu_account_init(unsigned long long ram,unsigned long long pool,unsigned long long ceiling,unsigned int objects,const char *path)
{
    pthread_mutex_lock(&account_lock);
    if (live_budgets || device_used || device_objects) { pthread_mutex_unlock(&account_lock); return -EBUSY; }
    if (!shared_exit_registered && !atexit(gpud_gpu_account_report)) shared_exit_registered=1;
    board=(struct gpud_memory_board){.ram=ram,.pool=pool,.total_limit=ceiling,.program_limit=~0ULL,.buffer_limit=~0ULL};
    memset(saved_memory,0,sizeof(saved_memory)); memset(overrides,0,sizeof(overrides));
    device_object_limit=objects;
    apply_locked();
    if (device_limit<(16ULL<<20) || !objects) { device_limit=0; pthread_mutex_unlock(&account_lock); return -ENOSPC; }
    int error=read_allowances(path);
    if (error) { device_limit=0; memset(classes,0,sizeof(classes)); }
    else apply_locked();
    pthread_mutex_unlock(&account_lock); return error;
}
void gpud_gpu_account_ceiling(unsigned long long total)
{
    pthread_mutex_lock(&account_lock);
    board.total_limit=total; apply_locked();
    pthread_mutex_unlock(&account_lock);
}
void gpud_gpu_account_surfaces(unsigned long long program,unsigned long long buffer)
{
    pthread_mutex_lock(&account_lock);
    board.program_limit=program; board.buffer_limit=buffer; apply_locked();
    pthread_mutex_unlock(&account_lock);
}
unsigned long long gpud_gpu_account_planned(const unsigned long long *saved)
{
    struct gpud_memory_plan plan;
    pthread_mutex_lock(&account_lock);
    gpud_memory_plan(&board,saved,&plan);
    pthread_mutex_unlock(&account_lock);
    return plan.value[GPUD_GPU_MEMORY_TOTAL];
}
void gpud_gpu_account_configure(const unsigned long long *saved)
{
    pthread_mutex_lock(&account_lock);
    memcpy(saved_memory,saved,sizeof(saved_memory)); apply_locked();
    pthread_mutex_unlock(&account_lock);
}
unsigned int gpud_gpu_account_check(unsigned int item,unsigned long long bytes,unsigned long long *limit)
{
    pthread_mutex_lock(&account_lock);
    unsigned int reason=gpud_memory_check(&board,saved_memory,item,bytes,limit);
    pthread_mutex_unlock(&account_lock);
    return reason;
}
void gpud_gpu_account_memory(struct gpud_gpu_memory_state *memory)
{
    pthread_mutex_lock(&account_lock);
    *memory=(struct gpud_gpu_memory_state){.version=GPUD_GPU_MEMORY_VERSION,.size=sizeof(*memory),
        .used_bytes=device_used,.reserve_bytes=active.reserve};
    for (unsigned int i=0;i<GPUD_GPU_MEMORY_ITEMS;i++)
        memory->values[i]=(struct gpud_gpu_memory_value){.saved_bytes=saved_memory[i],.active_bytes=active.value[i],
            .minimum_bytes=active.minimum[i],.maximum_bytes=active.maximum[i],
            .flags=active.refused&(1U<<i)?GPUD_GPU_MEMORY_REFUSED:0};
    pthread_mutex_unlock(&account_lock);
}
struct gpud_gpu_account *gpud_gpu_account_create(unsigned int class)
{
    if (class>=3) return NULL;
    struct gpud_gpu_account *budget=calloc(1,sizeof(*budget));
    if (!budget) return NULL;
    pthread_mutex_lock(&account_lock);
    if (!device_limit) { pthread_mutex_unlock(&account_lock); free(budget); return NULL; }
    budget->refs=1; budget->class=class; live_budgets++;
    pthread_mutex_unlock(&account_lock); return budget;
}
void gpud_gpu_budget_get(struct gpud_gpu_account *budget)
{
    pthread_mutex_lock(&account_lock);
    if (!budget || !budget->refs || budget->refs==UINT_MAX) abort();
    budget->refs++; pthread_mutex_unlock(&account_lock);
}
void gpud_gpu_budget_put(struct gpud_gpu_account *budget)
{
    if (!budget) return;
    pthread_mutex_lock(&account_lock);
    if (!budget->refs) abort();
    int last=!--budget->refs;
    if (last) { if (budget->committed || budget->reserved || !live_budgets) abort(); live_budgets--; }
    pthread_mutex_unlock(&account_lock); if (last) free(budget);
}
static int charge_locked(struct gpud_gpu_account *budget,unsigned long long bytes)
{
    unsigned long long limit=classes[budget->class].physical;
    int error=!bytes || budget->committed>limit || bytes>limit-budget->committed?-ENOSPC:0;
    if (error) fprintf(stderr,"pie-gpud: GPU ENOSPC limit=session_bytes used=%llu requested=%llu maximum=%llu class=%u\n",budget->committed,bytes,limit,budget->class);
    if (!error) budget->committed+=bytes;
    return error;
}
int gpud_gpu_budget_charge(struct gpud_gpu_account *budget,unsigned long long bytes)
{
    pthread_mutex_lock(&account_lock);
    int error=charge_locked(budget,bytes);
    pthread_mutex_unlock(&account_lock); return error;
}
void gpud_gpu_budget_uncharge(struct gpud_gpu_account *budget,unsigned long long bytes)
{
    pthread_mutex_lock(&account_lock);
    if (bytes>budget->committed) abort();
    budget->committed-=bytes; pthread_mutex_unlock(&account_lock);
}
static struct reservation **reservation_slot(struct gpud_gpu_account *budget,unsigned long long bytes)
{
    struct reservation **slot=&budget->reservations;
    while (*slot && (*slot)->bytes!=bytes) slot=&(*slot)->next;
    return slot;
}
int gpud_gpu_budget_reserve(struct gpud_gpu_account *budget,unsigned long long bytes)
{
    if (!bytes) return -EINVAL;
    pthread_mutex_lock(&account_lock);
    unsigned long long limit=classes[budget->class].virtual;
    int error=budget->reserved>limit || bytes>limit-budget->reserved?-ENOSPC:0;
    if (error) fprintf(stderr,"pie-gpud: GPU ENOSPC limit=session_virtual_bytes used=%llu requested=%llu maximum=%llu class=%u\n",budget->reserved,bytes,limit,budget->class);
    if (!error) error=charge_locked(budget,GPU_PAGE_BYTES);
    if (!error) {
        struct reservation **slot=reservation_slot(budget,bytes);
        if (!*slot) {
            *slot=calloc(1,sizeof(**slot));
            if (*slot) (*slot)->bytes=bytes;
            else { budget->committed-=GPU_PAGE_BYTES; error=-ENOMEM; }
        }
        if (!error) { (*slot)->count++; budget->reserved+=bytes; }
    }
    pthread_mutex_unlock(&account_lock); return error;
}
void gpud_gpu_budget_unreserve(struct gpud_gpu_account *budget,unsigned long long bytes)
{
    if (!bytes) return;
    pthread_mutex_lock(&account_lock);
    struct reservation **slot=reservation_slot(budget,bytes);
    if (!*slot || bytes>budget->reserved || budget->committed<GPU_PAGE_BYTES) abort();
    struct reservation *r=*slot;
    if (!--r->count) { *slot=r->next; free(r); }
    budget->committed-=GPU_PAGE_BYTES;
    budget->reserved-=bytes; pthread_mutex_unlock(&account_lock);
}
void gpud_gpu_budget_values(struct gpud_gpu_account *budget,unsigned long long *committed,unsigned long long *reserved)
{
    pthread_mutex_lock(&account_lock); *committed=budget->committed; *reserved=budget->reserved; pthread_mutex_unlock(&account_lock);
}
int gpud_gpu_device_charge(unsigned long long bytes)
{
    pthread_mutex_lock(&account_lock);
    int error=!bytes || device_used>device_limit || bytes>device_limit-device_used || device_objects>=device_object_limit?-ENOSPC:0;
    if (error || shared_refusals[0] || shared_refusals[1]) {
        unsigned long long now=account_now();
        shared_report_locked(now,0);
        if (error) {
            unsigned int kind=device_objects>=device_object_limit?0:1;
            if (!shared_refusals[0] && !shared_refusals[1]) shared_period_start=now;
            if (!shared_refusals[kind]++)
                fprintf(stderr,"pie-gpud: GPU ENOSPC limit=%s used=%llu requested=%llu maximum=%llu objects=%u object_limit=%u; repeats are counted\n",
                    kind?"shared_connection_bytes":"shared_objects",device_used,bytes,device_limit,device_objects,device_object_limit);
        }
    }
    if (!error) { device_used+=bytes; device_objects++; }
    pthread_mutex_unlock(&account_lock); return error;
}
void gpud_gpu_device_uncharge(unsigned long long bytes)
{
    if (!bytes) return;
    pthread_mutex_lock(&account_lock);
    if (bytes>device_used || !device_objects) abort();
    device_used-=bytes; device_objects--;
    if (shared_refusals[0] || shared_refusals[1]) shared_report_locked(account_now(),0);
    pthread_mutex_unlock(&account_lock);
}
void gpud_gpu_class_limits(const struct gpud_gpu_account *budget,unsigned int class,struct gpud_gpu_memory_limits *limits)
{
    pthread_mutex_lock(&account_lock);
    if (budget) class=budget->class;
    struct class_allowance allowance=classes[class<3?class:0];
    if (budget) {
        allowance.physical=larger(allowance.physical,budget->committed);
        allowance.virtual=larger(allowance.virtual,budget->reserved);
    }
    unsigned long long shared=larger(larger(device_limit,device_used),allowance.physical);
    *limits=(struct gpud_gpu_memory_limits){.version=GPUD_GPU_MEMORY_LIMITS_VERSION,.size=sizeof(*limits),
        .session_bytes=allowance.physical,.allocation_bytes=allowance.allocation,.shared_connection_bytes=shared,.session_virtual_bytes=allowance.virtual,
        .max_bos=GPUD_GPU_MAX_SESSION_BOS,.max_jobs=GPUD_GPU_MAX_JOBS,.max_sessions=GPUD_GPU_MAX_SESSIONS,.max_shared_objects=device_object_limit,
        .device_total_bytes=shared+active.reserve,.display_reserve_bytes=active.reserve,.device_used_bytes=device_used,
        .available_bytes=shared-device_used,.session_used_bytes=budget?budget->committed:0,
        .session_reserved_bytes=budget?budget->reserved:0,.client_class=budget?budget->class:class,.live_objects=device_objects};
    pthread_mutex_unlock(&account_lock);
}

void gpud_gpu_account_budget(unsigned long long *objects,unsigned long long *bytes,unsigned long long *object_limit,unsigned long long *byte_limit)
{
    pthread_mutex_lock(&account_lock);
    *objects=device_objects; *bytes=device_used; *object_limit=device_object_limit; *byte_limit=device_limit;
    pthread_mutex_unlock(&account_lock);
}
void gpud_gpu_account_limits(const struct gpud_gpu_account *account,struct gpud_gpu_memory_limits *limits)
{
    gpud_gpu_class_limits(account,0,limits);
}
void gpud_gpu_account_retain(struct gpud_gpu_account *account) { if (account) gpud_gpu_budget_get(account); }
void gpud_gpu_account_release(struct gpud_gpu_account *account) { gpud_gpu_budget_put(account); }
int gpud_gpu_account_reserve(struct gpud_gpu_account *account,unsigned long long bytes)
{
    return account?gpud_gpu_budget_reserve(account,bytes):-EINVAL;
}
void gpud_gpu_account_unreserve(struct gpud_gpu_account *account,unsigned long long bytes)
{
    if (account) gpud_gpu_budget_unreserve(account,bytes);
}
