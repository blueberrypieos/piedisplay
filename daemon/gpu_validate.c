/* SPDX-License-Identifier: BSD-2-Clause */

/* Copyright (c) 2026 The Blueberry Pie OS Authors */

#include <stddef.h>
#include <stdint.h>
#include "gpud_gpu_backend.h"
#include "gpud_settings.h"
static int zero(const void *data,size_t size)
{
    const unsigned char *p=data;
    for (size_t i=0;i<size;i++) if (p[i]) return 0;
    return 1;
}
unsigned int gpud_gpu_validate(const struct gpud_gpu_request *request)
{
    if (request->header.msgh_id!=GPUD_GPU_REQUEST_ID || request->header.msgh_size!=sizeof(*request) ||
        !(request->header.msgh_bits&MACH_MSGH_BITS_COMPLEX) || request->body.msgh_descriptor_count!=GPUD_GPU_PORTS ||
        MACH_MSGH_BITS_REMOTE(request->header.msgh_bits)!=MACH_MSG_TYPE_PORT_SEND_ONCE) return GPUD_GPU_INVALID;
    for (unsigned int i=0;i<GPUD_GPU_PORTS;i++)
        if (request->ports[i].type!=MACH_MSG_PORT_DESCRIPTOR ||
            (MACH_PORT_VALID(request->ports[i].name) && request->ports[i].disposition!=MACH_MSG_TYPE_PORT_SEND)) return GPUD_GPU_INVALID;
    if (request->version!=GPUD_GPU_VERSION) return GPUD_GPU_NOTSUP;
    const struct gpud_gpu_call *c=&request->call;
    if (c->opcode>=GPUD_GPU_DRIVER_FIRST && c->opcode<=GPUD_GPU_DRIVER_LAST) {
        if (c->bo_count>GPUD_GPU_MAX_BOS || c->blob_size>GPUD_GPU_MAX_BLOB ||
            c->in_fence_count>GPUD_GPU_MAX_FENCES || c->out_fence_count>GPUD_GPU_MAX_FENCES) return GPUD_GPU_BIG;
        for (unsigned int i=0;i<GPUD_GPU_MAX_FENCES;i++) {
            int in=i<c->in_fence_count, out=i<c->out_fence_count;
            if ((in?(!MACH_PORT_VALID(request->ports[GPUD_GPU_IN_PORT+i].name) || !c->in_values[i]):
                (request->ports[GPUD_GPU_IN_PORT+i].name || c->in_values[i])) ||
                (out?(!MACH_PORT_VALID(request->ports[GPUD_GPU_OUT_PORT+i].name) || !c->out_values[i]):
                (request->ports[GPUD_GPU_OUT_PORT+i].name || c->out_values[i]))) return GPUD_GPU_INVALID;
        }
        if (!zero(c->bos+c->bo_count,(GPUD_GPU_MAX_BOS-c->bo_count)*sizeof(c->bos[0])) ||
            !zero(c->blob+c->blob_size,GPUD_GPU_MAX_BLOB-c->blob_size)) return GPUD_GPU_INVALID;
        if (request->ports[1].name!=MACH_PORT_NULL || !MACH_PORT_VALID(request->ports[0].name)) return GPUD_GPU_INVALID;
        return 0;
    }
    if (c->opcode<GPUD_GPU_HELLO || c->opcode>GPUD_GPU_SET_MEMORY) return GPUD_GPU_NOTSUP;
    if (c->flags) return GPUD_GPU_INVALID;
    if (c->bo_count>GPUD_GPU_MAX_BOS || c->blob_size>GPUD_GPU_MAX_BLOB) return GPUD_GPU_BIG;
    int submit=(c->opcode>=GPUD_GPU_SUBMIT_CL && c->opcode<=GPUD_GPU_SUBMIT_CPU) || c->opcode==GPUD_GPU_PANFROST_SUBMIT;
    if (c->in_fence_count>GPUD_GPU_MAX_FENCES || c->out_fence_count>GPUD_GPU_MAX_FENCES) return GPUD_GPU_BIG;
    if (!submit && (c->in_fence_count || c->out_fence_count)) return GPUD_GPU_INVALID;
    for (unsigned int i=0;i<GPUD_GPU_MAX_FENCES;i++) {
        int in=i<c->in_fence_count, out=i<c->out_fence_count;
        if ((in?(!MACH_PORT_VALID(request->ports[GPUD_GPU_IN_PORT+i].name) || !c->in_values[i]):
            (request->ports[GPUD_GPU_IN_PORT+i].name || c->in_values[i])) ||
            (out?(!MACH_PORT_VALID(request->ports[GPUD_GPU_OUT_PORT+i].name) || !c->out_values[i]):
            (request->ports[GPUD_GPU_OUT_PORT+i].name || c->out_values[i]))) return GPUD_GPU_INVALID;
    }
    if ((!submit && c->bo_count) || (c->opcode==GPUD_GPU_SUBMIT_TFU && c->bo_count) ||
        (c->opcode!=GPUD_GPU_SUBMIT_CPU && c->blob_size) || (!submit && c->cookie)) return GPUD_GPU_INVALID;
    if (!zero(c->bos+c->bo_count,(GPUD_GPU_MAX_BOS-c->bo_count)*sizeof(c->bos[0])) ||
        !zero(c->blob+c->blob_size,GPUD_GPU_MAX_BLOB-c->blob_size)) return GPUD_GPU_INVALID;
    if (c->blob_size && (c->blob_size<8 || !zero(c->blob,8))) return GPUD_GPU_INVALID;
    if (c->opcode==GPUD_GPU_IMPORT_SURFACE ? !MACH_PORT_VALID(request->ports[1].name) : request->ports[1].name!=MACH_PORT_NULL)
        return GPUD_GPU_INVALID;
    size_t args=0;
    switch (c->opcode) {
    case GPUD_GPU_OPEN:
    case GPUD_GPU_GET_MEMORY_LIMITS:
        args=sizeof(uint64_t);
        if (c->args.values[0]>GPUD_GPU_CLASS_BACKGROUND) return GPUD_GPU_INVALID;
        break;
    case GPUD_GPU_SET_CLOCK:
        args=offsetof(struct gpud_gpu_clock,preset_count);
        if (c->args.clock.rate_hz || c->args.clock.minimum_hz || c->args.clock.maximum_hz ||
            c->args.clock.saved_hz>GPUD_SETTINGS_MAX_HZ) return GPUD_GPU_INVALID;
        break;
    case GPUD_GPU_SET_MEMORY:
        args=sizeof(c->args.memory_set);
        if (c->args.memory_set.item>=GPUD_GPU_MEMORY_ITEMS || c->args.memory_set.reason || c->args.memory_set.limit_bytes ||
            (c->args.memory_set.bytes&((1ULL<<20)-1)) || (c->args.memory_set.bytes>>20)>GPUD_SETTINGS_MAX_MIB) return GPUD_GPU_INVALID;
        break;
    case GPUD_GPU_IMPORT_SURFACE:
        args=sizeof(uint64_t);
        if (c->args.values[0]>1) return GPUD_GPU_INVALID;
        break;
    case GPUD_GPU_PANFROST_CREATE_HEAP:
        args=sizeof(c->args.heap);
        if (!c->args.heap.virtual_size || c->args.heap.virtual_size>((1ULL<<32)-(32ULL<<20)) ||
            c->args.heap.pad || c->args.heap.flags!=(GPUD_GPU_HEAP_NOEXEC|GPUD_GPU_HEAP_ALLOC_ON_FAULT)) return GPUD_GPU_INVALID;
        break;
    case GPUD_GPU_GET_PARAM:
    case GPUD_GPU_PANFROST_GET_PARAM: args=sizeof(c->args.param); break;
    case GPUD_GPU_PANFROST_SUBMIT:
        args=sizeof(c->args.panfrost_submit);
        if (c->args.panfrost_submit.in_syncs || c->args.panfrost_submit.in_sync_count ||
            c->args.panfrost_submit.out_sync || c->args.panfrost_submit.bo_handles ||
            c->args.panfrost_submit.bo_handle_count!=c->bo_count || !c->bo_count ||
            !c->args.panfrost_submit.jc || (c->args.panfrost_submit.jc&7) ||
            (c->args.panfrost_submit.requirements&~3U)) return GPUD_GPU_INVALID;
        break;
    case GPUD_GPU_SUBMIT_CL: args=sizeof(c->args.cl); break;
    case GPUD_GPU_SUBMIT_TFU: args=sizeof(c->args.tfu); break;
    case GPUD_GPU_SUBMIT_CSD: args=sizeof(c->args.csd); break;
    case GPUD_GPU_SUBMIT_CPU: args=sizeof(c->args.cpu); break;
    case GPUD_GPU_WAIT_BO: args=sizeof(c->args.wait); if (c->args.wait.pad) return GPUD_GPU_INVALID; break;
    case GPUD_GPU_RELEASE_BO: case GPUD_GPU_QUERY_DESTROY: args=sizeof(uint32_t); break;
    case GPUD_GPU_PERFMON_CREATE:
        args=sizeof(c->args.perfmon_create);
        if (c->args.perfmon_create.ncounters>32 || !zero(c->args.perfmon_create.counters+c->args.perfmon_create.ncounters,32-c->args.perfmon_create.ncounters))
            return GPUD_GPU_INVALID;
        break;
    case GPUD_GPU_PERFMON_DESTROY: args=sizeof(c->args.perfmon_destroy); break;
    case GPUD_GPU_PERFMON_GET_VALUES: args=sizeof(c->args.perfmon_values); break;
    case GPUD_GPU_PERFMON_GET_COUNTER: args=1; break;
    case GPUD_GPU_PERFMON_SET_GLOBAL: args=sizeof(c->args.perfmon_global); break;
    default: break;
    }
    if (!zero(c->args.bytes+args,sizeof(c->args)-args)) return GPUD_GPU_INVALID;
    if (c->opcode==GPUD_GPU_HELLO || c->opcode==GPUD_GPU_STATS || c->opcode==GPUD_GPU_GET_BACKEND || c->opcode==GPUD_GPU_GET_MEMORY_LIMITS ||
        c->opcode==GPUD_GPU_GET_CLOCK || c->opcode==GPUD_GPU_SET_CLOCK ||
        c->opcode==GPUD_GPU_GET_MEMORY || c->opcode==GPUD_GPU_SET_MEMORY) {
        if (c->session || request->ports[0].name) return GPUD_GPU_INVALID;
    } else if (!MACH_PORT_VALID(request->ports[0].name)) return GPUD_GPU_INVALID;
    return 0;
}
