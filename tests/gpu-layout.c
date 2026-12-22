/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */

#include <stddef.h>
#include "pie/gpud_gpu.h"
_Static_assert(sizeof(union gpud_gpu_args)==384,"GPU payload size");
_Static_assert(GPUD_GPU_GET_BACKEND==20 && GPUD_GPU_PANFROST_SUBMIT==22 && GPUD_GPU_PANFROST_CREATE_HEAP==23 && GPUD_GPU_GET_MEMORY_LIMITS==24 &&
    GPUD_GPU_GET_CLOCK==25 && GPUD_GPU_SET_CLOCK==26 && GPUD_GPU_GET_MEMORY==27 && GPUD_GPU_SET_MEMORY==28,"appended GPU opcodes");
_Static_assert(sizeof(struct gpud_gpu_clock)==296 && offsetof(struct gpud_gpu_clock,presets)==40,"GPU clock size");
_Static_assert(sizeof(struct gpud_gpu_memory_state)==144 && offsetof(struct gpud_gpu_memory_state,values)==24,"GPU memory state size");
_Static_assert(sizeof(struct gpud_gpu_memory_value)==40,"GPU memory value size");
_Static_assert(sizeof(struct gpud_gpu_memory_set)==24,"GPU memory request size");
_Static_assert(sizeof(struct gpud_gpu_backend_info)==56,"backend metadata size");
_Static_assert(sizeof(struct gpud_gpu_panfrost_submit)==40,"Panfrost submit size");
_Static_assert(sizeof(struct gpud_gpu_heap_create)==16,"private heap request size");
_Static_assert(GPUD_GPU_CAP_MEMORY_LIMITS==0x100,"memory limits capability");
_Static_assert(sizeof(struct gpud_gpu_memory_limits)==120,"memory limits size");
_Static_assert(offsetof(struct gpud_gpu_memory_limits,session_bytes)==8,"memory limits byte fields");
_Static_assert(offsetof(struct gpud_gpu_memory_limits,max_bos)==40,"memory limits object fields");
_Static_assert(offsetof(struct gpud_gpu_memory_limits,reserved)==56,"memory limits reserved field");
_Static_assert(sizeof(struct gpud_gpu_call)==17968,"GPU call size");
_Static_assert(sizeof(struct gpud_gpu_stats)==80,"GPU statistics size");
_Static_assert(sizeof(struct gpud_gpu_result_data)==536,"GPU result size");
_Static_assert(sizeof(struct gpud_gpu_request)==18216,"GPU request size");
_Static_assert(sizeof(struct gpud_gpu_reply)==568,"GPU reply size");
_Static_assert(sizeof(struct gpud_gpu_event)==64,"GPU event size");
_Static_assert(offsetof(struct gpud_gpu_request,call)==248,"GPU call offset");
_Static_assert(offsetof(struct gpud_gpu_call,in_fence_count)==16,"GPU input count offset");
_Static_assert(offsetof(struct gpud_gpu_call,out_fence_count)==20,"GPU output count offset");
_Static_assert(offsetof(struct gpud_gpu_call,in_values)==48,"GPU input values offset");
_Static_assert(offsetof(struct gpud_gpu_call,out_values)==112,"GPU output values offset");
_Static_assert(offsetof(struct gpud_gpu_call,args)==176,"GPU arguments offset");
_Static_assert(offsetof(struct gpud_gpu_call,bos)==560,"GPU BO array offset");
_Static_assert(offsetof(struct gpud_gpu_call,blob)==1584,"GPU blob offset");
_Static_assert(offsetof(struct gpud_gpu_stats,timeline_refs)==72,"GPU timeline statistics offset");
