/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include "gpud_gpu_span.h"

struct memory_range {
    struct memory_range *next, **prev;
    struct memory *owner;
    uint64_t start, length, offset;
};

#define GPUD_REACH_SESSIONS 4U
struct memory {
    struct memory *next, **prev, *pending_next, **pending_prev;
    struct memory *region_next, **region_prev, *path_next, **path_prev;
    struct memory_range logical, virtual, bus, descriptor;
    struct memory_range *bus_ranges;
    struct gpud_gpu_span_cursor dma_cursor;
    void *va;
    uint64_t length, address, retry_at, accounted;
    PIEGfxMemoryInfo info;
    unsigned int maps;
    int kind, deferred, releasing, rpc_only, mapping_live, gpu_exposed, gpu_held, cached_table, native_retired;
    int gpu_proved, display_busy, as_release, reach_all;
    unsigned int identity, busy_tries, gpu_maps, reach_count;
    unsigned long long reach[GPUD_REACH_SESSIONS];
    struct gpud_gpu_segment *segments;
    int surface_pool, keep_va;
    unsigned int console_width, console_height, console_stride;
    PIEGfxRegion region;
    void *mapping;
    uint64_t mapping_length, reads, writes;
    unsigned long long retire_mark;
    void (*retired)(void *);
    void *retired_context;
    const void *retired_owner;
    struct memory_charge *charges;
};
struct memory_charge {
    struct memory_charge *next;
    struct gpud_gpu_account *account;
    unsigned long long bytes;
};

#define MEMORY_HASH_BITS 15
struct memory_index {
    struct memory_range *buckets[1U << MEMORY_HASH_BITS];
    unsigned int counts[64];
    uint64_t classes;
};
static struct memory_index logical_index, virtual_index, bus_index, descriptor_index;
static struct memory *memories, *regions, *deferred_memories;
static struct memory *region_paths[256];
struct memory_walk {
    struct memory_walk *next, *prev;
    struct memory *current;
    int deferred;
};
static struct memory_walk *walks;

static inline unsigned int range_class(uint64_t length)
{
    return 63U - __builtin_clzll(length);
}

static inline struct memory_range **range_bucket(struct memory_index *index,uint64_t key,unsigned int shift)
{
    uint64_t hash=(key ^ ((uint64_t)shift << 32))*0x9e3779b97f4a7c15ULL;
    return &index->buckets[hash >> (64-MEMORY_HASH_BITS)];
}

static inline void range_add(struct memory_index *index,struct memory_range *range,
    struct memory *m,uint64_t start,uint64_t length,uint64_t offset)
{
    if (!length) return;
    unsigned int shift=range_class(length);
    struct memory_range **head=range_bucket(index,(start>>shift)>>1,shift);
    *range=(struct memory_range){*head,head,m,start,length,offset};
    if (*head) (*head)->prev=&range->next;
    *head=range;
    index->counts[shift]++;
    index->classes|=1ULL<<shift;
}

static inline void range_remove(struct memory_index *index,struct memory_range *range)
{
    if (!range->prev) return;
    unsigned int shift=range_class(range->length);
    if (!--index->counts[shift]) index->classes&=~(1ULL<<shift);
    *range->prev=range->next;
    if (range->next) range->next->prev=range->prev;
    range->prev=NULL;
}

static inline struct memory_range *range_find(struct memory_index *index,uint64_t address,int exact)
{
    struct memory_range *best=NULL;
    for (uint64_t classes=index->classes;classes;classes&=classes-1) {
        unsigned int shift=__builtin_ctzll(classes);
        uint64_t key=(address>>shift)>>1;
        unsigned int buckets=exact || !key?1:2;
        for (unsigned int i=0;i<buckets;i++) {
            for (struct memory_range *r=*range_bucket(index,key-i,shift);r;r=r->next) {
                if (address<r->start || address-r->start>=r->length || (exact && r->start!=address)) continue;
                if (!best || r->owner->address>best->owner->address ||
                    (r->owner==best->owner && r->offset<best->offset)) best=r;
                if (index==&logical_index || index==&descriptor_index) return best;
            }
        }
    }
    return best;
}

static inline struct memory *memory_at(uint64_t address)
{
    struct memory_range *r=range_find(&logical_index,address,0);
    return r?r->owner:NULL;
}

static inline struct memory *memory_handle(const void *handle)
{
    struct memory_range *r=range_find(&descriptor_index,(uintptr_t)handle,1);
    return r?r->owner:NULL;
}

static inline void memory_va(struct memory *m,void *va)
{
    range_remove(&virtual_index,&m->virtual);
    m->va=va;
    if (va) range_add(&virtual_index,&m->virtual,m,(uintptr_t)va,m->length,0);
}

static inline struct memory **region_bucket(const char *path)
{
    unsigned int hash=0;
    while (*path) hash=hash*33U+(unsigned char)*path++;
    return &region_paths[hash%256];
}

static inline void memory_link(struct memory *m)
{
    m->next=memories;
    m->prev=&memories;
    if (memories) memories->prev=&m->next;
    memories=m;
    range_add(&descriptor_index,&m->descriptor,m,(uintptr_t)m,1,0);
    if (!m->address) return;
    range_add(&logical_index,&m->logical,m,m->address,m->length,0);
    if (m->va) range_add(&virtual_index,&m->virtual,m,(uintptr_t)m->va,m->length,0);
    if (m->kind==1) {
        m->region_next=regions;
        m->region_prev=&regions;
        if (regions) regions->region_prev=&m->region_next;
        regions=m;
        m->path_prev=region_bucket(m->region.nodePath);
        m->path_next=*m->path_prev;
        if (m->path_next) m->path_next->path_prev=&m->path_next;
        *m->path_prev=m;
    }
    if (!m->info.handle) return;
    if (m->segments) {
        uint64_t offset=0;
        for (unsigned int i=0;i<m->info.segmentCount;i++) {
            struct gpud_gpu_segment *s=&m->segments[i];
            range_add(&bus_index,&m->bus_ranges[i],m,s->bus,s->length,offset);
            offset+=s->length;
        }
    } else range_add(&bus_index,&m->bus,m,m->info.busAddress,m->length,0);
}

static unsigned int held_objects;
static unsigned long long held_bytes;

static inline void memory_held(struct memory *m,int held)
{
    if (m->gpu_held==held) return;
    m->gpu_held=held;
    if (m->info.target!=kPIEGfxTargetMali && m->info.target!=kPIEGfxTargetV3D && m->info.target!=kPIEGfxTargetAdreno) return;
    if (held) { held_objects++; held_bytes+=m->info.length; }
    else { held_objects--; held_bytes-=m->info.length; }
}

static inline void defer_memory(struct memory *m)
{
    if (m->deferred) return;
    m->deferred=1;
    m->pending_next=deferred_memories;
    m->pending_prev=&deferred_memories;
    if (deferred_memories) deferred_memories->pending_prev=&m->pending_next;
    deferred_memories=m;
}

static inline void walk_begin(struct memory_walk *walk,int deferred)
{
    *walk=(struct memory_walk){walks,NULL,deferred?deferred_memories:memories,deferred};
    if (walks) walks->prev=walk;
    walks=walk;
}

static inline void walk_end(struct memory_walk *walk)
{
    if (walks==walk) walks=walk->next;
    else walk->prev->next=walk->next;
    if (walk->next) walk->next->prev=walk->prev;
}

static inline void memory_unlink(struct memory *m)
{
    if (!m || memory_handle(m)!=m) gpud_platform_panic("pie-gpud: unregistered memory descriptor");
    for (struct memory_walk *w=walks;w;w=w->next)
        if (w->current==m) w->current=w->deferred?m->pending_next:m->next;
    memory_held(m,0);
    *m->prev=m->next;
    if (m->next) m->next->prev=m->prev;
    if (m->pending_prev) {
        *m->pending_prev=m->pending_next;
        if (m->pending_next) m->pending_next->pending_prev=m->pending_prev;
    }
    if (m->region_prev) {
        *m->path_prev=m->path_next;
        if (m->path_next) m->path_next->path_prev=m->path_prev;
        *m->region_prev=m->region_next;
        if (m->region_next) m->region_next->region_prev=m->region_prev;
    }
    range_remove(&descriptor_index,&m->descriptor);
    range_remove(&logical_index,&m->logical);
    range_remove(&virtual_index,&m->virtual);
    if (m->bus_ranges) {
        for (unsigned int i=0;i<m->info.segmentCount;i++) range_remove(&bus_index,&m->bus_ranges[i]);
        free(m->bus_ranges);
    } else range_remove(&bus_index,&m->bus);
}
