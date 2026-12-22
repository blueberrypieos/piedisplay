/* SPDX-License-Identifier: MIT */

/* Copyright (c) 2026 The Blueberry Pie OS Authors */
/* Define GPUD_NO_MACH_MESSAGES to leave out the Mach message layouts. */

#ifndef PIE_GPUD_GPU_H
#define PIE_GPUD_GPU_H
#include <stdint.h>
#ifndef GPUD_NO_MACH_MESSAGES
#include <mach/mach.h>
#endif
#define GPUD_GPU_SERVICE "com.blueberrypieos.system.gpud.gpu"
#define GPUD_GPU_VERSION 1U
#define GPUD_GPU_REQUEST_ID 0x50494730
#define GPUD_GPU_REPLY_ID 0x50494731
#define GPUD_GPU_EVENT_ID 0x50494732
#define GPUD_GPU_MAX_BOS 256U
#define GPUD_GPU_MAX_SESSION_BOS 16384U
#define GPUD_GPU_MAX_BLOB 16384U
#define GPUD_GPU_MAX_QUERIES 64U
#define GPUD_GPU_MAX_SESSIONS 16U
#define GPUD_GPU_MAX_JOBS 64U
#define GPUD_GPU_MAX_WAITERS 8U
#define GPUD_GPU_MAX_TIMELINE_REFS 64U
#define GPUD_GPU_MEMORY_LIMITS_VERSION 1U
#define GPUD_GPU_MAX_FENCES 8U
#define GPUD_GPU_IN_PORT 2U
#define GPUD_GPU_OUT_PORT (GPUD_GPU_IN_PORT + GPUD_GPU_MAX_FENCES)
#define GPUD_GPU_PORTS (2U + 2U * GPUD_GPU_MAX_FENCES)
#define GPUD_GPU_CAP_CPU_JOBS 2ULL
#define GPUD_GPU_CAP_PERFMON 4ULL
#define GPUD_GPU_CAP_AVAILABLE 8ULL
#define GPUD_GPU_CAP_TIMELINES 16ULL
#define GPUD_GPU_CAP_V3D 32ULL
#define GPUD_GPU_CAP_PANFROST 64ULL
#define GPUD_GPU_CAP_PRIVATE_HEAPS 128ULL
#define GPUD_GPU_CAP_MEMORY_LIMITS 256ULL
#define GPUD_GPU_CAP_EXECUTABLE_IMPORTS 512ULL
#define GPUD_GPU_IMPORT_EXECUTABLE 1U
#define GPUD_GPU_HEAP_NOEXEC 1U
#define GPUD_GPU_HEAP_ALLOC_ON_FAULT 2U
/* Authorized users can query Hello and Stats without AVAILABLE. Open returns
 * NODEV. Stats reports unknown power without calling an unavailable backend.
 */
/* Use init 7 or later to enforce the system-prefix reservation.
 * The daemon refuses an occupied name.
 * Root and members of the video group may open one session per complete
 * audit-token identity. The audit token supplies the effective UID and GID.
 * Group lookup by name also checks supplementary membership. A missing group
 * admits only root. Other users receive ACCESS, 13, for every valid RPC except
 * GetClock and GetMemory, including Hello and Stats. Admitted clients must be trusted: GPU page tables are shared
 * and command lists and shaders can access other sessions' GPU memory.
 * The event port identifies that session. Death closes it after retirement.
 * The service also watches the calling process, matched by its audit token,
 * and closes the session when it exits. A send right to one of the
 * service's own ports is refused with INVALID.
 * Set the event port's queue limit to at least GPUD_GPU_MAX_JOBS with
 * MACH_PORT_LIMITS_INFO. COMPLETE that finds the queue full is kept and sent
 * again later, in the order the service found it. A full queue never ends the
 * session. A dead port does. If the service cannot watch the process, the
 * session ends only through its event port.
 * Clients request MACH_NOTIFY_DEAD_NAME on the bootstrap service send right
 * and receive notifications on their event queue. GPU sessions use numeric
 * identifiers and have no separate session port. Validate the kernel audit
 * trailer and release the extra dead-name reference. Service death ends all
 * pending waits. Stop RPCs and local cleanup requests immediately. Cancel
 * the notification request before dropping a live service right.
 * Native in/out sync handles are private and are never accepted from clients.
 * Submissions return a job ID and send COMPLETE with that ID and cookie.
 * Query handles are private completion objects for CPU query availability;
 * they are not submission fences. TIMELINES permits up to eight input and
 * eight output IOSurfaceTimeline points per submission. Values are nonzero.
 * Inputs must already be reached or pending. A job waits for its inputs
 * without a time limit. A stuck input holds back the job's outputs and later
 * points on those timelines until it is reached or the job's session ends.
 * Outputs extend a timeline's pending value strictly. Outputs need
 * pieosurface 4. With an older kernel extension they return NOTSUP. Completion, failure and cancellation all resolve
 * outputs. COMPLETE reports the job result; a reached point alone promises
 * retirement, not valid rendered content. Output points on one timeline
 * resolve in submission order across sessions. Untracked pending external
 * outputs return BUSY. Close and death cancel queued work before releasing
 * dependencies. Running stages retire and required cache drains finish first.
 * Input timelines are not signalled.
 * All results are the positive numbers of enum gpud_gpu_result. NOTSUP is 95, TIME is 62.
 */
/* IMPORT_SURFACE args.values[0] carries IMPORT_EXECUTABLE or zero.
 * Executable Panfrost imports are at most 16 MiB. Their GPU address is aligned
 * to the next power of two at least as large as the allocation. The allocation
 * stays within one 16 MiB region. Oversize imports return BIG. Invalid size,
 * alignment or flags return INVALID. V3D rejects executable imports with NOTSUP.
 */
enum gpud_gpu_opcode {
    GPUD_GPU_HELLO = 1, GPUD_GPU_OPEN, GPUD_GPU_CLOSE, GPUD_GPU_STATS,
    GPUD_GPU_GET_PARAM, GPUD_GPU_IMPORT_SURFACE, GPUD_GPU_RELEASE_BO,
    GPUD_GPU_SUBMIT_CL, GPUD_GPU_SUBMIT_TFU, GPUD_GPU_SUBMIT_CSD,
    GPUD_GPU_SUBMIT_CPU, GPUD_GPU_WAIT_BO, GPUD_GPU_PERFMON_CREATE,
    GPUD_GPU_PERFMON_DESTROY, GPUD_GPU_PERFMON_GET_VALUES,
    GPUD_GPU_PERFMON_GET_COUNTER, GPUD_GPU_PERFMON_SET_GLOBAL,
    GPUD_GPU_QUERY_CREATE, GPUD_GPU_QUERY_DESTROY,
    GPUD_GPU_GET_BACKEND, GPUD_GPU_PANFROST_GET_PARAM, GPUD_GPU_PANFROST_SUBMIT,
    GPUD_GPU_PANFROST_CREATE_HEAP, GPUD_GPU_GET_MEMORY_LIMITS,
    GPUD_GPU_GET_CLOCK, GPUD_GPU_SET_CLOCK,
    GPUD_GPU_GET_MEMORY, GPUD_GPU_SET_MEMORY,
};
/* GET_CLOCK and SET_CLOCK use session zero and no ports. Any local user may
 * send GET_CLOCK. It returns the current rate, the range, the saved rate in
 * saved_hz, zero for auto, and preset_count presets in ascending order.
 * Only effective UID 0 may send SET_CLOCK, others receive PERM. SET_CLOCK
 * carries a preset or zero for auto in saved_hz, and zero in every other
 * field. Auto keeps the driver's default rate. The service saves the value
 * and applies it again when it starts. INVALID means the rate is not a
 * preset, NOTSUP that the GPU driver has no clock control, BUSY that a
 * session has unfinished jobs and IO that the setting was not saved.
 */
#define GPUD_GPU_MAX_CLOCK_PRESETS 32U
struct gpud_gpu_clock {
    uint64_t rate_hz, minimum_hz, maximum_hz, saved_hz;
    uint32_t preset_count, flags;
    uint64_t presets[GPUD_GPU_MAX_CLOCK_PRESETS];
};
/* GET_MEMORY and SET_MEMORY use session zero and no ports. Any local user may
 * send GET_MEMORY. It returns three limits: the memory all programs share, the
 * most one program may use and the largest single buffer. saved_bytes is zero
 * for auto. active_bytes is the value in force. REFUSED means the saved value
 * is outside the range on this device and the automatic value is used.
 * used_bytes counts all programs. reserve_bytes is the part of the total that
 * programs cannot use.
 * Only effective UID 0 may send SET_MEMORY, others receive PERM. SET_MEMORY
 * carries the item, and in bytes a multiple of 1 MiB or zero for auto. Every
 * other field is zero. The service saves the value, applies it and answers
 * like GET_MEMORY. The new limits apply to the next allocation of every
 * program. When one or all programs hold more than a lowered limit,
 * GET_MEMORY_LIMITS reports the memory held as that limit until enough is
 * released. INVALID means nothing was saved. The reply then repeats the item
 * and the bytes, with the reason and the limit that was broken. NODEV means
 * that no GPU is available. IO means the setting was not saved. IO with
 * reason DRIVER_REFUSED means the driver refused the new total.
 */
enum gpud_gpu_memory_item {
    GPUD_GPU_MEMORY_TOTAL, GPUD_GPU_MEMORY_PROGRAM, GPUD_GPU_MEMORY_BUFFER, GPUD_GPU_MEMORY_ITEMS,
};
enum gpud_gpu_memory_reason {
    GPUD_GPU_MEMORY_ACCEPTED, GPUD_GPU_MEMORY_TOO_SMALL, GPUD_GPU_MEMORY_ABOVE_DEVICE,
    GPUD_GPU_MEMORY_ABOVE_TOTAL, GPUD_GPU_MEMORY_ABOVE_PROGRAM,
    GPUD_GPU_MEMORY_BELOW_PROGRAM, GPUD_GPU_MEMORY_BELOW_BUFFER, GPUD_GPU_MEMORY_DRIVER_REFUSED,
};
#define GPUD_GPU_MEMORY_VERSION 1U
#define GPUD_GPU_MEMORY_REFUSED 1U
struct gpud_gpu_memory_value {
    uint64_t saved_bytes, active_bytes, minimum_bytes, maximum_bytes, flags;
};
struct gpud_gpu_memory_state {
    uint32_t version, size;
    uint64_t used_bytes, reserve_bytes;
    struct gpud_gpu_memory_value values[GPUD_GPU_MEMORY_ITEMS];
};
struct gpud_gpu_memory_set { uint32_t item, reason; uint64_t bytes, limit_bytes; };
/* Opcodes GPUD_GPU_DRIVER_FIRST to GPUD_GPU_DRIVER_LAST belong to the GPU
 * driver that GET_BACKEND names. pie-gpud checks the session, the ports, the
 * message, the blob size and bo_count first. The driver's private_check then
 * accepts or refuses the call. Without that check these opcodes return NOTSUP.
 * GET_BACKEND reports GPUD_GPU_DRIVER_V3D or GPUD_GPU_DRIVER_PANFROST for a
 * driver that implements that opcode set and says so in its GPU info. For any
 * other driver it reports GPUD_GPU_DRIVER_VENDOR with the driver's name.
 * Clients choose the private opcode set by that name.
 */
#define GPUD_GPU_DRIVER_FIRST 0x1000U
#define GPUD_GPU_DRIVER_LAST 0x1fffU
enum gpud_gpu_client_class { GPUD_GPU_CLASS_DEFAULT,GPUD_GPU_CLASS_INTERACTIVE,GPUD_GPU_CLASS_BACKGROUND };
enum gpud_gpu_driver { GPUD_GPU_DRIVER_NONE=0, GPUD_GPU_DRIVER_V3D=1, GPUD_GPU_DRIVER_PANFROST=2, GPUD_GPU_DRIVER_VENDOR=3 };
struct gpud_gpu_backend_info {
    uint32_t driver, major, minor, patch;
    uint64_t flags;
    uint8_t name[32];
};
struct gpud_gpu_panfrost_submit {
    uint64_t jc, in_syncs;
    uint32_t in_sync_count, out_sync;
    uint64_t bo_handles;
    uint32_t bo_handle_count, requirements;
};
struct gpud_gpu_heap_create { uint64_t virtual_size; uint32_t flags, pad; };
struct gpud_gpu_memory_limits {
    uint32_t version, size;
    uint64_t session_bytes, allocation_bytes, shared_connection_bytes, session_virtual_bytes;
    uint32_t max_bos, max_jobs, max_sessions, max_shared_objects;
    uint64_t reserved;
    uint64_t device_total_bytes,display_reserve_bytes,device_used_bytes,available_bytes;
    uint64_t session_used_bytes,session_reserved_bytes;
    uint32_t client_class,live_objects;
};
enum gpud_gpu_result {
    GPUD_GPU_OK = 0, GPUD_GPU_PERM = 1, GPUD_GPU_NOENT = 2,
    GPUD_GPU_IO = 5, GPUD_GPU_BIG = 7, GPUD_GPU_NOMEM = 12,
    GPUD_GPU_ACCESS = 13, GPUD_GPU_FAULT = 14, GPUD_GPU_BUSY = 16, GPUD_GPU_NODEV = 19,
    GPUD_GPU_INVALID = 22, GPUD_GPU_NOSPC = 28, GPUD_GPU_RANGE = 34, GPUD_GPU_TIME = 62,
    GPUD_GPU_NOTSUP = 95, GPUD_GPU_TIMEDOUT = 110, GPUD_GPU_CANCELLED = 125,
};
#define GPUD_GPU_COMPLETE 1U
#define GPUD_GPU_SUBMIT_CL_FLUSH_CACHE 1U
#define GPUD_GPU_SUBMIT_EXTENSION 2U
#define GPUD_GPU_PERFMON_CLEAR_GLOBAL 1U
enum gpud_gpu_param {
    GPUD_GPU_PARAM_UIFCFG, GPUD_GPU_PARAM_HUB_IDENT1, GPUD_GPU_PARAM_HUB_IDENT2,
    GPUD_GPU_PARAM_HUB_IDENT3, GPUD_GPU_PARAM_CORE0_IDENT0, GPUD_GPU_PARAM_CORE0_IDENT1,
    GPUD_GPU_PARAM_CORE0_IDENT2, GPUD_GPU_PARAM_SUPPORTS_TFU, GPUD_GPU_PARAM_SUPPORTS_CSD,
    GPUD_GPU_PARAM_SUPPORTS_CACHE_FLUSH, GPUD_GPU_PARAM_SUPPORTS_PERFMON,
    GPUD_GPU_PARAM_SUPPORTS_MULTISYNC, GPUD_GPU_PARAM_SUPPORTS_CPU,
    GPUD_GPU_PARAM_MAX_PERF_COUNTERS, GPUD_GPU_PARAM_SUPPORTS_SUPER_PAGES,
    GPUD_GPU_PARAM_GLOBAL_RESETS, GPUD_GPU_PARAM_CONTEXT_RESETS,
    GPUD_GPU_PARAM_DMA_MASK=0x10000, GPUD_GPU_PARAM_PA_BITS, GPUD_GPU_PARAM_MMU_DEBUG,
};
/* DMA_MASK is the inclusive bus limit after applying the hardware PA width
 * and the 36-bit PTE encoding limit. PA_BITS and MMU_DEBUG report the raw
 * hardware width and register value. An unreachable import returns RANGE.
 */
enum gpud_gpu_extension_id {
    GPUD_GPU_EXT_MULTI_SYNC=1, GPUD_GPU_EXT_INDIRECT_CSD=2, GPUD_GPU_EXT_TIMESTAMP=3,
    GPUD_GPU_EXT_RESET_TIMESTAMP=4, GPUD_GPU_EXT_COPY_TIMESTAMP=5,
    GPUD_GPU_EXT_RESET_PERFORMANCE=6, GPUD_GPU_EXT_COPY_PERFORMANCE=7,
};
/* These payloads keep the field order and widths of the V3D driver requests. In a request,
 * bo_handles is zero and bo_handle_count equals call.bo_count. call.bos
 * contains session BO handles. TFU uses its four inline BO handles instead.
 * Every extensions pointer and CPU-array pointer is a byte offset into
 * call.blob, never an address. Offset zero means absent. Nonzero offsets
 * are aligned to 8 and bounded by blob_size. The first 8 blob bytes are zero.
 * Arrays and extensions occupy separate, nonoverlapping blob ranges.
 * Native extension IDs 2..7 select the CPU jobs. MULTI_SYNC is unsupported.
 * The server relocates only validated copies before it calls the driver.
 * Clients bracket CPU access with IOSurfaceLock/Unlock and finish writes
 * before submission. They wait for completion before reading GPU results.
 * Write-combined surfaces are recommended. Mutable IOSurface values are
 * never evidence of the allocation's cache mode.
 */
struct gpud_gpu_get_param { uint32_t param, pad; uint64_t value; };
struct gpud_gpu_submit_cl {
    uint32_t bcl_start, bcl_end, rcl_start, rcl_end;
    uint32_t in_sync_bcl, in_sync_rcl, out_sync, qma, qms, qts;
    uint64_t bo_handles;
    uint32_t bo_handle_count, flags, perfmon_id, pad;
    uint64_t extensions;
};
struct gpud_gpu_submit_tfu {
    uint32_t icfg, iia, iis, ica, iua, ioa, ios, coef[4], bo_handles[4];
    uint32_t in_sync, out_sync, flags;
    uint64_t extensions;
    struct { uint32_t ioc, pad; } v71;
};
struct gpud_gpu_submit_csd {
    uint32_t cfg[7], coef[4];
    uint64_t bo_handles;
    uint32_t bo_handle_count, in_sync, out_sync, perfmon_id;
    uint64_t extensions;
    uint32_t flags, pad;
};
struct gpud_gpu_submit_cpu { uint64_t bo_handles; uint32_t bo_handle_count, flags; uint64_t extensions; };
struct gpud_gpu_extension { uint64_t next; uint32_t id, flags; };
struct gpud_gpu_indirect_csd {
    struct gpud_gpu_extension base;
    struct gpud_gpu_submit_csd submit;
    uint32_t indirect, offset, wg_size, wg_uniform_offsets[3];
};
struct gpud_gpu_timestamp_query { struct gpud_gpu_extension base; uint64_t offsets, syncs; uint32_t count, pad; };
struct gpud_gpu_reset_timestamp_query { struct gpud_gpu_extension base; uint64_t syncs; uint32_t offset, count; };
struct gpud_gpu_copy_timestamp_query {
    struct gpud_gpu_extension base;
    uint8_t do_64bit, do_partial, availability_bit, pad;
    uint32_t offset, stride, count;
    uint64_t offsets, syncs;
};
struct gpud_gpu_reset_performance_query {
    struct gpud_gpu_extension base; uint64_t syncs; uint32_t count, nperfmons; uint64_t kperfmon_ids;
};
struct gpud_gpu_copy_performance_query {
    struct gpud_gpu_extension base;
    uint8_t do_64bit, do_partial, availability_bit, pad;
    uint32_t offset, stride, nperfmons, ncounters, count;
    uint64_t syncs, kperfmon_ids;
};
struct gpud_gpu_wait_bo { uint32_t handle, pad; uint64_t timeout_ns; };
struct gpud_gpu_perfmon_create { uint32_t id, ncounters; uint8_t counters[32]; };
struct gpud_gpu_perfmon_destroy { uint32_t id; };
struct gpud_gpu_perfmon_get_values { uint32_t id, pad; uint64_t values_ptr; };
struct gpud_gpu_perfmon_get_counter { uint8_t counter, name[64], category[32], description[256], reserved[7]; };
struct gpud_gpu_perfmon_set_global { uint32_t flags, id; };
union gpud_gpu_args {
    struct gpud_gpu_backend_info backend;
    struct gpud_gpu_memory_limits memory_limits;
    struct gpud_gpu_panfrost_submit panfrost_submit;
    struct gpud_gpu_heap_create heap;
    struct gpud_gpu_get_param param;
    struct gpud_gpu_submit_cl cl;
    struct gpud_gpu_submit_tfu tfu;
    struct gpud_gpu_submit_csd csd;
    struct gpud_gpu_submit_cpu cpu;
    struct gpud_gpu_wait_bo wait;
    struct gpud_gpu_perfmon_create perfmon_create;
    struct gpud_gpu_perfmon_destroy perfmon_destroy;
    struct gpud_gpu_perfmon_get_values perfmon_values;
    struct gpud_gpu_perfmon_get_counter perfmon_counter;
    struct gpud_gpu_perfmon_set_global perfmon_global;
    struct gpud_gpu_clock clock;
    struct gpud_gpu_memory_state memory;
    struct gpud_gpu_memory_set memory_set;
    uint64_t values[32];
    uint8_t bytes[384];
};
struct gpud_gpu_stats {
    uint64_t sessions, bos, jobs, ptes, buffers, imports, bytes, resets;
    uint32_t power_state, soc;
    uint64_t timeline_refs;
};
enum gpud_gpu_power_state { GPUD_GPU_POWER_OFF=0, GPUD_GPU_POWER_ON=1, GPUD_GPU_POWER_UNKNOWN=2 };
struct gpud_gpu_call {
    uint32_t opcode, flags, bo_count, blob_size;
    uint32_t in_fence_count, out_fence_count;
    uint64_t session, request_id, cookie;
    uint64_t in_values[GPUD_GPU_MAX_FENCES], out_values[GPUD_GPU_MAX_FENCES];
    union gpud_gpu_args args;
    uint32_t bos[GPUD_GPU_MAX_BOS];
    uint8_t blob[GPUD_GPU_MAX_BLOB];
};
struct gpud_gpu_result_data {
    uint32_t result, handle, server_version, reserved;
    uint64_t request_id, session, cookie, job, address, length, capabilities;
    union gpud_gpu_args args;
    struct gpud_gpu_stats stats;
};
#ifndef GPUD_NO_MACH_MESSAGES
/* Fixed native arm64 messages. COPY_SEND descriptors: session event port,
 * then the IOSurface port for ImportSurface only, eight input timeline ports
 * and eight output timeline ports. Counts select each prefix. Unused ports,
 * values, bytes, padding, flags and array entries are zero.
 * OPEN args.values[0] selects DEFAULT, INTERACTIVE or BACKGROUND. GetMemoryLimits
 * uses the same class input. An open caller receives its own class and live
 * session charges. Other callers receive that class allowance and device usage.
 * Hello, Stats, GetBackend and GetMemoryLimits use session zero and no event
 * port. Open has an event port and session zero. Session requests repeat the
 * same event port, session and
 * audit identity. Close cancels queued jobs and is acknowledged once jobs
 * and BOs are retired. Statistics count retained timeline references too.
 * WaitBO uses a relative timeout in nanoseconds and returns the remaining
 * timeout. At most eight deferred WaitBO calls may belong to one session.
 * Close answers them with CANCELLED unless the device has failed.
 * A session may retain at most 64 input and output timeline references,
 * including terminal outputs waiting for ordered signalling or a retry.
 * GPU sessions share at most 1008 references, leaving 16 reserved for display.
 * Exceeding a cap returns NOSPC, 28, before retaining a BO or promising output.
 * WaitBO replies can be deferred while other sessions continue running.
 */
struct gpud_gpu_request {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t ports[GPUD_GPU_PORTS];
    uint32_t version;
    struct gpud_gpu_call call;
};
struct gpud_gpu_reply {
    mach_msg_header_t header;
    uint32_t version, opcode;
    struct gpud_gpu_result_data data;
};
struct gpud_gpu_event {
    mach_msg_header_t header;
    uint32_t version, kind, result, reserved;
    uint64_t session, job, cookie;
};
#endif
#endif
