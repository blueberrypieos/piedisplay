/* SPDX-License-Identifier: MIT */

/* Copyright (c) 2026 The Blueberry Pie OS Authors */

/* The calls a pie-gpud driver bundle may make into pie-gpud.
 * pie-gpud exports exactly these functions. A driver links with
 * -bundle -bundle_loader against /usr/lib/pie-gpud/pie-gpud-link.
 * Device paths are IODeviceTree paths of at most GPUD_PLATFORM_PATH_SIZE bytes.
 * Functions that return int return 0 or a negative Darwin errno value
 * unless stated otherwise.
 */
#ifndef PIE_GPUD_PLATFORM_H
#define PIE_GPUD_PLATFORM_H
#include <stdint.h>
#include <pie/gpud_display.h>
#include <pie/gpud_gpu.h>
#ifdef __cplusplus
extern "C" {
#endif

#define GPUD_PLATFORM_PATH_SIZE 256U

enum { GPUD_LOOP_DISPLAY, GPUD_LOOP_GPU, GPUD_LOOP_COUNT };
enum { GPUD_WAKE_MESSAGE=1U, GPUD_WAKE_GPU=2U, GPUD_WAKE_TIMELINE=4U,
    GPUD_WAKE_DISPLAY=8U, GPUD_WAKE_TIMEOUT=16U };

struct gpud_framebuffer {
    unsigned long long address, length;
    unsigned int width, height, stride;
    void *pixels;
};
struct gpud_counts {
    unsigned long long allocations, buffers, mappings, threads, handles;
    unsigned long long console_buffers, console_bytes;
};
struct gpud_display_memory {
    unsigned long long pool_capacity, buffer_bytes, console_bytes, client_limit;
    unsigned long long pool_free, largest_free;
    unsigned int pool_stats;
    unsigned int retained_stats;
    unsigned long long retained_count, retained_bytes;
};
#define GPUD_IRQ_LATENCY_REFERENCE_NS 1000000ULL
#define GPUD_IRQ_LATENCY_LIMIT_NS 1250000ULL
struct gpud_latency { unsigned long long samples, minimum, maximum, total, at_least_1ms, masked_maximum; };
struct gpud_surface {
    unsigned long long length, bus;
    unsigned int width, height, pitch, format, identity;
    void *handle;
};
/* modifier is a DRM format modifier, zero for linear. Offsets are in bytes
 * from gpud_surface.bus. The first plane is at offset 0. plane_count is 1 to
 * 3, and 1 for a surface without planes. Unused offsets and pitches are zero.
 */
struct gpud_surface_layout {
    unsigned long long modifier, offsets[4];
    unsigned int pitches[4];
    unsigned int plane_count, reserved;
};
struct gpud_timeline_point {
    unsigned int port;
    unsigned long long value;
};
struct gpud_gpu_account;
struct gpud_gpu_segment {
    unsigned long long bus, length;
};
struct gpud_gpu_memory {
    void *handle, *pixels;
    unsigned long long address, length;
    unsigned int count, identity;
    const struct gpud_gpu_segment *segments;
};
struct gpud_gpu_reach_ops {
    void (*lock)(void *context);
    void (*unlock)(void *context);
    unsigned int (*slots)(void *context, const unsigned long long *sessions, unsigned int count, int all);
    void *context;
};
#define GPUD_TARGET_GPU (~0U)
#define GPUD_TARGET_KEEP_POWERED (1U << 31)
struct gpud_target_info {
    unsigned int flags, reserved;
    unsigned long long dma_mask;
};
struct gpud_clock_info {
    unsigned long long rate_hz, minimum_hz, maximum_hz;
    unsigned int flags, reserved;
};
#define GPUD_CLOCK_RANGE 1U
#define GPUD_CLOCK_STATE_KNOWN 1U
#define GPUD_CLOCK_STATE_ON 2U
enum { GPUD_POWER_ON, GPUD_POWER_OFF, GPUD_POWER_RESET, GPUD_POWER_QUERY,
    GPUD_POWER_HOLD, GPUD_POWER_RELEASE, GPUD_POWER_SUSPEND };
enum { GPUD_GPU_TABLE_DRIVER, GPUD_GPU_TABLE_CLIENT, GPUD_GPU_TABLE_GMU, GPUD_GPU_TABLE_COUNT };
enum { GPUD_GPU_FIRMWARE_NONE, GPUD_GPU_FIRMWARE_ACTIVE, GPUD_GPU_FIRMWARE_REFUSED };
#define GPUD_GPU_FIRMWARE_LIMIT 65536U
struct gpud_gpu_hardware {
    unsigned int firmware;
    int firmware_result;
    unsigned int power_step, fault_count, fault_source, fault_status, fault_syndrome, fault_stream;
    unsigned long long fault_address, fault_table;
};
#define GPUD_THREAD_REALTIME 1U
#define GPUD_CONSOLE_LIVE 1U
#define GPUD_GPU_ALLOC_CONTIGUOUS 1U
#define GPUD_GPU_ALLOC_CACHED 2U
#define GPUD_GPU_ALLOC_ALL_SPACES 4U
#define GPUD_GPU_RETIRE_DUE 1U
#define GPUD_GPU_RETIRE_YIELD 2U
#define GPUD_GPU_RETIRE_DISPLAY 4U
struct gpud_gpu_memory_status {
    unsigned long long objects, bytes, object_limit, byte_limit;
    unsigned long long held_objects, held_bytes;
    unsigned int pending, batch;
};
struct gpud_platform_counters {
    struct gpud_counts counts;
    unsigned int memory_errors, interrupt_errors, scheduling_errors, reserved;
    struct gpud_latency interrupt_latency;
};

/* Memory. gpud_platform_malloc_pages returns pages that
 * gpud_platform_kvtophys can translate. The allocations counter counts those
 * that are not yet freed. gpud_platform_dma_alloc returns physically
 * contiguous memory below mask, with its CPU address in va.
 * gpud_platform_memory_free frees DMA memory, GPU memory, imported memory
 * and pinned surfaces. gpud_platform_md_phys returns the physical address at
 * offset within such memory. gpud_platform_dma_address and
 * gpud_platform_cpu_address return 1 when they translate the address, and 0
 * when it is not in device memory.
 */
void *gpud_platform_malloc_pages(unsigned long size);
void gpud_platform_free_pages(void *p, unsigned long size);
uint64_t gpud_platform_kvtophys(const void *va);
void *gpud_platform_dma_alloc(unsigned long size, uint64_t mask, void **va);
void gpud_platform_memory_free(void *handle);
uint64_t gpud_platform_md_phys(void *handle, uint64_t offset);
void gpud_platform_cache_flush_phys(uint64_t pa, unsigned long len);
int gpud_platform_dma_address(uint64_t pa, uint64_t *bus);
int gpud_platform_cpu_address(uint64_t bus, uint64_t *pa);

/* Device access. Register I/O runs between gpud_platform_io_begin and
 * gpud_platform_io_end. gpud_platform_io_fail records an error in the open
 * scope. It returns 1 when a scope is open and 0 otherwise.
 * gpud_platform_mem_range returns 0, or -1 when the node has no such range.
 * gpud_platform_irq_count returns the number of interrupts of the node.
 * gpud_platform_dma_reach stores the node's DMA reach, or 0, and returns 0.
 * gpud_platform_irq_attach returns NULL on failure. The handler runs on an
 * interrupt thread, as a call into the driver that attached it.
 */
uint64_t gpud_platform_io_read(const volatile void *address, unsigned int width);
void gpud_platform_io_write(uint64_t value, volatile void *address, unsigned int width);
void gpud_platform_io_copy(void *to, const void *from, unsigned long count, int direction, int fill);
void *gpud_platform_map_phys(uint64_t pa, unsigned long size, void **handle);
void gpud_platform_unmap_phys(void *handle);
void gpud_platform_io_begin(void);
int gpud_platform_io_end(void);
int gpud_platform_io_status(void);
int gpud_platform_io_fail(int error);
int gpud_platform_dma_reach(const char *path, uint64_t *reach);
int gpud_platform_mem_range(const char *path, int index, uint64_t *pa, uint64_t *len);
int gpud_platform_irq_count(const char *path);
void *gpud_platform_irq_attach(const char *path, int source, void (*fn)(void *), void *arg, const char *name);
void gpud_platform_irq_enable(void *irq);
void gpud_platform_irq_disable(void *irq);
void gpud_platform_irq_sync(void *irq);
void gpud_platform_irq_detach(void *irq);

/* Threads, time and the daemon. A thread started here belongs to the group
 * of the driver that started it, and runs every selected driver's
 * thread_exit when it ends. GPUD_THREAD_REALTIME gives the thread the
 * time-constraint policy. gpud_threads_drain waits up to timeout_ns for the
 * threads of the calling driver's group. It returns 0 when none is left, and
 * -ETIMEDOUT when the time runs out first.
 * gpud_platform_panic logs and ends the process. gpud_phase writes a durable
 * trace record. gpud_should_stop is true once pie-gpud is stopping.
 * gpud_loop_wake wakes a GPUD_LOOP_* loop with GPUD_WAKE_* reasons.
 * gpud_platform_counters reads the resource counters and error counts.
 */
int gpud_platform_thread_start(void (*fn)(void *), void *arg, unsigned int flags);
int gpud_threads_drain(unsigned long long timeout_ns);
uint64_t gpud_platform_uptime_ns(void);
__attribute__((__noreturn__)) void gpud_platform_panic(const char *s);
void gpud_phase(const char *phase, unsigned long long object, long long value);
int gpud_should_stop(void);
void gpud_loop_wake(unsigned int loop, unsigned int reason);
void gpud_platform_counters(struct gpud_platform_counters *counters);

/* Targets, power and clocks. gpud_platform_target reports a PIEGfx target's
 * flags and DMA mask. GPUD_TARGET_GPU names the GPU target from info, whose
 * flags include GPUD_TARGET_KEEP_POWERED when pie-gpud keeps the GPU powered
 * while idle. gpud_platform_gpu_power runs a GPUD_POWER_* operation on that
 * target. It stores an enum gpud_gpu_power_state in *state. It works on the
 * V3D, Mali and Adreno targets only, and returns -ENODEV for others. ON, OFF
 * and QUERY work on all, RESET on V3D and Mali. The first ON after pie-gpud
 * starts or the GPU target changes also rereads the target's DMA mask. On V3D, call
 * gpud_gpu_mmu(0) before OFF. Otherwise memory held for the MMU cannot
 * retire. HOLD needs the V3D on with its MMU off. It keeps the GPU powered
 * while held memory retires, and RELEASE ends the hold. SUSPEND stops Mali
 * interrupts and mappings before a system suspend. Other operations return
 * -EOPNOTSUPP. The epoch advances on each suspend notice and each busy GPU
 * clock reply. Compare it around a start that failed. Clocks are PIEGfx
 * clock ids. gpud_platform_display_handoff tells the firmware that the
 * display has been handed over.
 */
int gpud_platform_target(unsigned int target, struct gpud_target_info *info);
int gpud_platform_gpu_power(unsigned int operation, unsigned int *state);
unsigned long long gpud_platform_gpu_power_epoch(void);
int gpud_platform_clock_get(unsigned int clock, unsigned int query, struct gpud_clock_info *info);
int gpud_platform_clock_set_rate(unsigned int clock, unsigned long long rate_hz);
int gpud_platform_clock_set_state(unsigned int clock, int on, unsigned int *state);
int gpud_platform_display_handoff(void);

/* Adreno only. Other targets return -ENODEV. gpud_platform_gpu_table_set
 * gives the kernel the bus address of a top-level table for a
 * GPUD_GPU_TABLE_* space, or 0 to turn the space off. The table must lie in memory from
 * gpud_gpu_alloc. gpud_platform_gpu_table_flush drops cached translations.
 * Both work with and without power. Free memory only after it has left every
 * table and the flush has succeeded. The kernel can retire it while the GPU
 * runs. gpud_platform_gpu_firmware has the secure firmware check and start
 * the zap shader's file. The GPU's cores must have power. It returns 0 if the
 * shader runs already, and -EPERM after a refusal, which lasts until the
 * system restarts. gpud_platform_gpu_hardware reads the zap shader's state
 * and the last fault of the translation unit.
 */
int gpud_platform_gpu_table_set(unsigned int space, uint64_t table);
int gpud_platform_gpu_table_flush(unsigned int space);
int gpud_platform_gpu_firmware(const void *image, unsigned long size);
int gpud_platform_gpu_hardware(struct gpud_gpu_hardware *hardware);

/* Display and console. gpud_display_memory reads the display pool figures.
 * gpud_surface_pin pins a client surface by its port. Free it with
 * gpud_platform_memory_free. gpud_surface_layout reads the memory layout of a
 * surface by its port. It takes a port in state->ports during check and
 * commit, and a port that gpud_surface_pin accepts. Call it on the thread
 * that runs the display ops. It needs driver minor 2. gpud_surface.pitch is
 * the pitch of the first plane. gpud_console_canvas returns the retained
 * console canvas of the given size, or with GPUD_CONSOLE_LIVE the live
 * console at any size. gpud_console_set_shown reports whether the console
 * is on screen.
 */
void gpud_display_memory(struct gpud_display_memory *memory);
int gpud_surface_pin(unsigned int port, struct gpud_surface *surface);
int gpud_surface_layout(unsigned int port, struct gpud_surface_layout *layout);
int gpud_console_canvas(unsigned int width, unsigned int height, unsigned int flags,
    struct gpud_framebuffer *fb, unsigned long long *bus);
int gpud_console_set_shown(int shown);

/* GPU memory. gpud_gpu_alloc allocates GPU memory for the GPU target with
 * GPUD_GPU_ALLOC_* flags. With an account, the memory is charged to it until
 * it retires. It returns NULL and sets errno on failure: EINVAL for a zero
 * size or unknown flags, ENOSPC when a limit refuses the memory, and ENOMEM
 * otherwise. gpud_gpu_memory_import imports a client surface. Its segments
 * stay valid until the memory is freed. gpud_gpu_memory_import_dma leaves
 * pixels NULL. Use gpud_gpu_memory_cpu_map to obtain a CPU address and
 * gpud_gpu_memory_cpu_end after each successful map. The address stays
 * valid until the last matching end. gpud_gpu_memory_on_retire calls
 * retired once the memory has retired, as a call into the driver that
 * registered it. gpud_gpu_validate_dma checks a GPU mapping and marks the
 * memory exposed to the GPU. gpud_gpu_reach_register and gpud_gpu_reach_map
 * let pie-gpud prove that no GPU address space still maps memory before it
 * retires. They are for GPUs with several address spaces. reach_map records
 * that session space maps the memory, with delta +1 or -1. Before a release,
 * pie-gpud calls lock, then slots for the sessions that map each object,
 * then unlock. slots returns the bitmask of hardware address-space slots
 * that hold any of those sessions. With all set it returns every live slot.
 */
void *gpud_gpu_alloc(unsigned long size, uint64_t mask, unsigned int flags, struct gpud_gpu_account *account, void **va);
int gpud_gpu_memory_import(unsigned int port, struct gpud_gpu_memory *memory);
int gpud_gpu_memory_import_dma(unsigned int port, struct gpud_gpu_memory *memory);
int gpud_gpu_memory_cpu_map(void *handle, void **pixels);
int gpud_gpu_memory_cpu_begin(void *handle);
void gpud_gpu_memory_cpu_end(void *handle);
int gpud_gpu_memory_on_retire(void *handle, void (*retired)(void *), void *context);
int gpud_gpu_validate_dma(unsigned long long address, unsigned long long bus, unsigned long long length);
void gpud_gpu_reach_register(const struct gpud_gpu_reach_ops *ops);
void gpud_gpu_reach_map(void *memory, unsigned long long space, int delta);

/* Accounts. pie-gpud creates one account for each GPU session and passes it
 * to open. gpud_gpu_account_charge charges memory to an account once, until
 * the memory retires. It returns -EINVAL for a NULL account and for memory
 * that is releasing or deferred. gpud_gpu_account_reserve charges bytes
 * against session_virtual_bytes and one 16 KiB page against session_bytes.
 * It returns -EINVAL for a NULL account or zero bytes, -ENOSPC if either
 * limit would be exceeded and -ENOMEM if the reservation record cannot be
 * allocated. Match each successful reserve with one unreserve of the same
 * size on the same account. This returns both charges. Unreserve ignores
 * zero bytes. Retain an account to keep it after close. Retain, release
 * and unreserve ignore a NULL account. pie-gpud ends the process if a
 * nonzero unreserve lacks a matching reservation, a driver releases more
 * references than it holds, or the last release leaves any charges.
 */
int gpud_gpu_account_charge(struct gpud_gpu_account *account, void *memory);
int gpud_gpu_account_reserve(struct gpud_gpu_account *account, unsigned long long bytes);
void gpud_gpu_account_unreserve(struct gpud_gpu_account *account, unsigned long long bytes);
void gpud_gpu_account_retain(struct gpud_gpu_account *account);
void gpud_gpu_account_release(struct gpud_gpu_account *account);
void gpud_gpu_account_limits(const struct gpud_gpu_account *account, struct gpud_gpu_memory_limits *limits);

/* Retirement. gpud_gpu_mmu reports whether the GPU MMU is active.
 * gpud_gpu_retirement_fail latches a GPU fault that stops retirement, and
 * gpud_gpu_retirement_error reads it. gpud_gpu_retire retires memory with
 * GPUD_GPU_RETIRE_* flags: 0 for all, DUE for memory due now, DUE and YIELD
 * for at most limit objects. GPUD_GPU_RETIRE_DISPLAY alone retires display
 * memory. gpud_gpu_requests_pending is true while clients wait.
 */
void gpud_gpu_mmu(int active);
void gpud_gpu_retirement_fail(int error);
int gpud_gpu_retirement_error(void);
void gpud_gpu_retire(unsigned int flags, unsigned int limit);
void gpud_gpu_memory_status(struct gpud_gpu_memory_status *status);
int gpud_gpu_requests_pending(void);

/* GPU clock. gpud_gpu_clock_rejected reports that the GPU driver rejected the
 * requested rate when it resumed the GPU, and the rate it kept. pie-gpud then
 * restores the saved setting to the kept rate.
 */
void gpud_gpu_clock_rejected(unsigned long long requested, unsigned long long accepted, int error);

/* Fences. gpud_timelines_create_gpu makes a set of input and output timeline
 * points for a GPU session. With no points it stores NULL.
 * gpud_timelines_ready returns 1 once the inputs have signalled, 0 while one
 * is not reached, and a negative error once one failed. A set fails when an
 * input fails, when its session closes, or when the GPU fails.
 * gpud_timelines_finish ends and frees the set. It signals the outputs in
 * order and returns 0. For a failed set it fails the outputs and returns the
 * set's error. It returns -EIO when a timeline call failed.
 * gpud_timelines_fail ends the set like finish, but fails its outputs. Call
 * it for a job that faulted or did not run. It returns error, or -ECANCELED
 * when error is not negative. The set is not valid after either call.
 */
int gpud_timelines_create_gpu(unsigned long long session, const struct gpud_timeline_point *inputs, unsigned int in_count,
    const struct gpud_timeline_point *outputs, unsigned int out_count, void **result);
int gpud_timelines_ready(void *set);
int gpud_timelines_finish(void *set);
int gpud_timelines_fail(void *set, int error);
#ifdef __cplusplus
}
#endif
#endif
