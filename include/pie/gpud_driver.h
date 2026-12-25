/* SPDX-License-Identifier: MIT */

/* Copyright (c) 2026 The Blueberry Pie OS Authors */

/* Driver bundles for pie-gpud.
 * pie-gpud run opens every *.bundle file in GPUD_DRIVER_DIRECTORY in name
 * order. It loads each with dlopen(RTLD_NOW|RTLD_LOCAL) and calls
 * gpud_driver_entry(GPUD_DRIVER_ABI_VERSION). A bundle that does not support
 * that version returns NULL. pie-gpud never unloads a bundle that passed
 * these checks.
 *
 * Roles. roles is a mask of GPUD_DRIVER_ROLE_DISPLAY and GPUD_DRIVER_ROLE_GPU.
 * Once pie-gpud has opened the display and GPU devices, it calls probe once
 * for each role the driver declares. probe returns 1 to accept that role on
 * this device, and 0 or a negative error to decline. A NULL probe accepts.
 * For each role pie-gpud picks the accepting driver with the highest
 * priority. Name order breaks ties. Drivers shipped with PIE use priority 0.
 * A vendor driver uses a higher priority to take precedence. pie-gpud logs
 * the driver chosen for each role, or none and the reason. A driver chosen
 * for no role is not started. A driver may fill both roles.
 * The display role supplies displays and the console hooks. A display
 * driver needs at least one display. The GPU role supplies gpu.
 *
 * Set abi to GPUD_DRIVER_ABI_VERSION and size to sizeof(struct gpud_driver).
 * struct gpud_driver only grows at the end within an ABI version. pie-gpud
 * accepts a size of at least GPUD_DRIVER_V1_SIZE, the end of gpu. It copies
 * only the later fields that lie wholly within the size, and treats the rest
 * as NULL. command_check, group, minor, clock_get and clock_set are such
 * fields. Every other struct in
 * this header and in pie/gpud_platform.h is frozen within an ABI version.
 * Changing one of them, or the meaning or signature of a gpud_platform.h
 * function, needs a new GPUD_DRIVER_ABI_VERSION and a new
 * pie-gpud-driver-abi-N package name. Removing a gpud_platform.h function
 * also needs a new version.
 *
 * Minor versions. Set minor to GPUD_DRIVER_ABI_MINOR. A larger minor marks a
 * change in the meaning of a gpud_platform.h function that a GPU backend
 * must follow. pie-gpud refuses a driver with a gpu table and a minor below
 * GPUD_DRIVER_GPU_MINOR. Minor 1: gpud_timelines_ready returns a negative
 * error for a failed input. The job then does not run, and the driver calls
 * gpud_timelines_fail for it. The driver also calls gpud_timelines_fail for
 * every job that faulted, failed to submit or was cancelled. Minor 2 adds
 * gpud_surface_layout and the GPUD_DISPLAY_STATE_MATRIX and RANGE_FULL bits
 * in the flags of a plane state. A display driver with minor 2 reads both.
 * pie-gpud then reports GPUD_DISPLAY_CAP_LAYOUTS and accepts buffers with
 * several planes or a format modifier. A driver with a smaller minor gets
 * linear buffers with one plane and no colour bits.
 *
 * name is required. Every other field of struct gpud_driver may be NULL or
 * 0, which selects the built-in behaviour. A group that is set is not empty.
 * console_status and console_check are both set or both NULL. Each display
 * entry needs ops, start and stop. Its capabilities may hold only
 * GPUD_DRIVER_DISPLAY_CAPS. In its ops, generation, outputs, planes, check,
 * commit, hud_swap, poll and acquire are required. discard, close, evict,
 * owned, retired, stats, vblank and vblank_arm may be NULL. vblank and
 * vblank_arm are both set or both NULL. pie-gpud reports
 * GPUD_DISPLAY_CAP_VBLANK only when they are set. A gpu table needs every
 * function except private_check. pie-gpud refuses a driver that breaks these
 * rules.
 *
 * Starting and stopping. pie-gpud starts each chosen driver once, in name
 * order. It stops runtime and graphics each in the reverse of the order in
 * which they started. Interrupt delivery runs from before graphics_start or
 * a command until graphics_stop or the command ends. pie-gpud starts every
 * chosen runtime before it starts interrupt delivery, also for a fallback,
 * and stops interrupt delivery before any runtime_stop. So runtime_start and
 * runtime_stop may wait for the threads of their group. Interrupt delivery
 * and its handles stay until every graphics_stop has succeeded. Until then
 * no runtime starts or stops. A driver command runs with that driver's
 * runtime started. When runtime_start or graphics_start fails, pie-gpud
 * stops the graphics of every driver in reverse order, then calls
 * runtime_stop for the failed driver. Each role of that driver then falls
 * back to the next accepting driver, or to the built-in behaviour, and the
 * other drivers start their graphics again. If the failed driver, or the
 * graphics of another driver, does not stop, no other driver takes their
 * roles. They keep the built-in behaviour, and pie-gpud stops those drivers
 * again at the final teardown. Both stop functions return 0 when there is
 * nothing to stop. A display stop and graphics_stop return
 * GPUD_DRIVER_SCANOUT_KEPT when the scan-out stays on screen. Otherwise
 * pie-gpud retires display memory after them.
 * thread_exit runs on each thread that gpud_platform_thread_start started,
 * as it ends, for every started driver. It ignores threads the driver did
 * not start.
 *
 * Errors. pie-gpud and its drivers use Darwin errno values. A driver call
 * returns 0, a positive result where stated, or a negative errno value.
 * error receives the positive value of a negative driver result and returns
 * a positive Darwin errno value. pie-gpud negates the answer. Display and
 * console results go through the display driver's error. GPU results go
 * through the GPU driver's error, and pie-gpud then sends them to clients in
 * the numbering of enum gpud_gpu_result. Errno values 1 to 34 keep their
 * numbers, except EDEADLK. EAGAIN is sent as 11. ETIME is sent as
 * GPUD_GPU_TIME, ENOTSUP and EOPNOTSUPP as GPUD_GPU_NOTSUP, ETIMEDOUT as
 * GPUD_GPU_TIMEDOUT and ECANCELED as GPUD_GPU_CANCELLED. Other values are
 * sent as GPUD_GPU_IO.
 *
 * Threads. pie-gpud calls gpud_driver_entry, probe, info, runtime_start,
 * runtime_stop, graphics_start, graphics_stop, command_check and command on
 * its main thread, one at a time. It calls the display start and stop, the
 * display ops and the console hooks on the main thread before and after the
 * display service runs, and on the display service thread while it runs. It
 * calls the gpu ops on the GPU service thread, one at a time. state_set,
 * device_error, graphics_ready and thread_exit may run on any thread at any
 * time.
 * Interrupt handlers run on interrupt threads. A retired callback runs on
 * the thread that retires the memory, with no pie-gpud lock held. The reach
 * ops run with the pie-gpud scanout and reach locks held, and without the
 * memory lock. They must not allocate, free or retire memory, or wait for
 * another pie-gpud call. A driver must not call gpud_gpu_alloc,
 * gpud_gpu_reach_map or gpud_platform_memory_free while it holds the lock
 * that ops->lock takes.
 *
 * Groups. Drivers that share state, such as bundles that use one shared
 * library, set group to the same name. They then form one group. A NULL
 * group makes the driver a group of its own.
 *
 * Thread ownership. pie-gpud tracks which driver it is calling on each
 * thread, including the callbacks above. A thread that
 * gpud_platform_thread_start starts belongs to the group of the driver whose
 * call started it, and so do the threads it starts. gpud_threads_drain waits
 * only for the threads of the calling driver's group. runtime_stop returns 0
 * once the driver's own use has stopped. The last driver of a group to stop
 * must end every thread of the group before it returns 0. pie-gpud waits for
 * no thread of a group after that. A driver without runtime_stop gets a stop
 * that drains the threads of its group. That stop fails while another driver
 * of the group still has threads, so the drivers of a group need
 * runtime_stop.
 *
 * GPU callbacks. initialize runs once before the first session. open creates
 * a session and close ends it. pie-gpud calls close only after idle returns
 * true. call runs one opcode. cancel stops the queued work of a closing
 * session. poll returns 1 and fills job, cookie and result for a finished
 * job, and 0 when none is left. result is 0 or a negative errno value.
 * publish_outputs reaches the outputs of finished jobs while pie-gpud holds
 * their completions back. check_inputs looks at the input timelines of a
 * session. input_due returns the gpud_platform_uptime_ns time when
 * check_inputs should run again, or ~0 for none. maintenance_due returns the
 * time when collect should run next, or ~0. collect frees finished work and
 * memory. quiet returns true when the GPU needs no periodic wakeup.
 * wait_begin starts a wait on a handle. wait_ready returns 1 when it has
 * finished, 0 while it waits, or a negative error. wait_end ends the wait in
 * every case. state_set passes an enum gpud_gpu_device_state and an error.
 * It may run on any thread, including from a device fault. device_error
 * returns the latched device error, or 0. pie-gpud calls it synchronously
 * from each access to GPU registers and from its power and GPU service code,
 * with or without the pie-gpud memory lock held.
 * That can be on any thread, interrupt threads included, at the same time as
 * any other callback, and from inside another GPU callback of the same
 * driver. pie-gpud passes a negative result through error in the same way.
 * So device_error, and error for that result, must not access registers,
 * call a gpud_platform function, allocate, free, wait or take a lock that
 * the driver holds while it accesses registers or calls pie-gpud. shutdown
 * runs once after the last session has closed. graphics_ready returns true
 * while the driver's graphics hold the devices. pie-gpud then keeps the
 * device information it read when it connected.
 *
 * Console hooks. console_defer(1) asks the driver to hold back console setup
 * while pie-gpud starts its displays, and console_defer(0) lets it run.
 * console_pending returns true while setup is held back. console_status
 * returns the console result and the number of connected outputs.
 * console_check does the same at each display event, retries a console that
 * was short of display memory, and returns GPUD_DRIVER_CONSOLE_PENDING while
 * setup runs. console_waiting returns true while the console waits for
 * display memory. console_short_count counts the times display memory was
 * short. console_quiesce stops console output for good. pie-gpud calls the
 * console hooks only for the display driver it chose.
 *
 * Display callbacks. The state passed to check and commit, its planes, ports
 * and surfaces, and the HUD offer are valid during the call only. Each
 * surface handle belongs to pie-gpud. Never pass it to
 * gpud_platform_memory_free. pie-gpud calls evict with the surface identity
 * before it releases the surface. The handle is valid until then. owned runs
 * after a presented commit that allowed a modeset or disabled an output.
 * close runs before pie-gpud stops a display whose owner has gone. poll
 * fills one update and returns 1, or returns 0 when none is ready. kind is a
 * GPUD_DISPLAY_* event. A PRESENTED update carries the commit's result, and
 * may carry a nonzero token. pie-gpud then keeps the replaced buffers until
 * retired(token) returns a positive value. direct is true when the frame
 * went straight to scan-out, and hud_latched when a queued HUD swap is
 * visible.
 *
 * pie-gpud counts a start in GPUD_DRIVER_START_MARKER just before it first
 * calls into a driver. It clears the count once the GPU has finished
 * initialising and the run has lasted GPUD_DRIVER_STABLE_SECONDS. A failure
 * of pie-gpud itself, or a requested stop, takes the start back once the
 * teardown has finished cleanly. After three counted starts, pie-gpud starts
 * without drivers until the marker is removed or a run without drivers stays
 * up as long. It then logs the file names of the bundles that were active
 * in the counted starts. In the marker and the log, a space, a percent sign
 * and each byte outside printable ASCII is written as %XX. A name that does
 * not fit is logged when it is dropped, and the skip message says that more
 * were not recorded. Installing or removing a driver package removes the
 * marker.
 *
 * Commands. pie-gpud driver list prints each bundle, its driver name, roles
 * and priority, and whether it loads. It opens no device and takes no lock.
 * pie-gpud driver NAME COMMAND [ARGUMENTS] hands the command to the driver
 * named NAME, without probe. command_check runs first, before pie-gpud
 * opens any device. It returns 0 to accept the arguments or the exit status
 * to use. pie-gpud refuses the command with exit status 75 while another
 * pie-gpud holds GPUD_DRIVER_LOCK or its job is loaded. It then opens the
 * display and GPU devices, calls info to set up the GPU target, calls
 * runtime_start, starts interrupt delivery and calls command. Afterwards it
 * stops interrupt delivery and calls runtime_stop. graphics_start and the
 * services are not used for a command. command starts and stops whatever
 * else it needs. pie-gpud exits with the result of command. A
 * result above 255 exits with 255, and a negative result exits with 1.
 *
 * Displays. planes lists the format pairs that each plane can show. pie-gpud
 * passes a buffer to check and commit only on a plane that lists its format
 * and modifier. pie-gpud passes the client surfaces of the planes in
 * state->surfaces. When a state is enabled and allows a modeset, pie-gpud
 * offers a HUD in state->hud: two surface ports, their size and the front
 * index. Otherwise hud is NULL. check returns a negative error or one of:
 * 0 when the offer is unused and the HUD is unchanged,
 * GPUD_DISPLAY_HUD_SHOWN when the commit shows the offered HUD, or
 * GPUD_DISPLAY_HUD_NONE when the commit turns the HUD off on this output.
 * pie-gpud applies the result after a successful commit. acquire takes
 * GPUD_DISPLAY_ACQUIRE_UNRECOVERED when the console cannot be recovered.
 * pie-gpud calls SetGraphics after acquire succeeds, and retires display
 * memory after each PRESENTED update.
 *
 * hud_swap returns 0 when the swap is queued. The new HUD buffer is then
 * visible after a later poll update for that output with hud_latched set.
 * GPUD_HUD_SYNC means the new buffer is visible on return.
 * GPUD_HUD_DEFERRED means nothing was swapped. A negative result is a
 * failure. After GPUD_HUD_DEFERRED or a failure, pie-gpud tries again at the
 * next display event.
 *
 * Display and console calls return negative errors that error() maps to
 * errno values. console_check returns GPUD_DRIVER_CONSOLE_PENDING while the
 * console is still being set up.
 *
 * GPU. info runs once when the driver is chosen for the GPU role. It fills
 * target with the PIEGfx target of the GPU, family with the GPUD_GPU_CAP_*
 * bits always reported, capabilities with the bits reported while the GPU is
 * usable, and backend with the GPUD_GPU_GET_BACKEND reply. pie-gpud replaces
 * a driver id other than GPUD_GPU_DRIVER_V3D and GPUD_GPU_DRIVER_PANFROST
 * with GPUD_GPU_DRIVER_VENDOR, and the name with the driver's name. It
 * returns 0 when the GPU is usable. Otherwise the GPU role falls back as
 * after a failed start. open gets the session's account. pie-gpud holds a
 * reference until close returns. Retain the account to keep it longer. call
 * gets the surface reference for opcodes that import a surface, and NULL
 * otherwise. pie-gpud fills the buffers, imports, bytes and timeline_refs
 * statistics after stats. suspend runs before a system suspend and must stop
 * GPU work by deadline. resume runs after it with GPUD_GPU_RESUME_RESET when
 * the GPU was reset and GPUD_GPU_RESUME_LOST when it was lost. pie-gpud
 * marks the GPU failed before a LOST resume. Opcodes GPUD_GPU_DRIVER_FIRST
 * to GPUD_GPU_DRIVER_LAST pass the generic checks, then private_check, which
 * returns 0 or a GPUD_GPU_* error. pie-gpud sends any other value, negative
 * values included, as GPUD_GPU_INVALID. With no private_check, those opcodes
 * fail with GPUD_GPU_NOTSUP.
 *
 * GPU clock. clock_get and clock_set are both set or both NULL. pie-gpud
 * calls them for the GPU driver only, on the GPU service thread. clock_get
 * fills rate_hz, the range, request_hz and count presets in ascending
 * order, each a rate the GPU can run at its current voltage. clock_set takes
 * a preset or zero for the driver's default rate, and returns -EINVAL for
 * any other rate. pie-gpud calls clock_set while no session has unfinished
 * jobs, and once after initialize with the saved rate. The rate stays in
 * force across GPU power changes until the next clock_set.
 */
#ifndef PIE_GPUD_DRIVER_H
#define PIE_GPUD_DRIVER_H
#include <stddef.h>
#include <pie/gpud_platform.h>
#ifdef __cplusplus
extern "C" {
#endif

#define GPUD_DRIVER_ABI_VERSION 1U
#define GPUD_DRIVER_ABI_MINOR 2U
#define GPUD_DRIVER_GPU_MINOR 1U
#define GPUD_DRIVER_LAYOUT_MINOR 2U
#define GPUD_DRIVER_DIRECTORY "/usr/lib/pie-gpud/drivers"
#define GPUD_DRIVER_CONSOLE_PENDING 1
#define GPUD_DRIVER_DISPLAY_CAPS GPUD_DISPLAY_CAP_HOTPLUG
#define GPUD_DRIVER_START_MARKER "/var/run/pie-gpud/driver-starts"
#define GPUD_DRIVER_STABLE_SECONDS 60U
#define GPUD_DRIVER_LOCK "/var/run/pie-gpud/lock"

enum gpud_gpu_device_state { GPUD_GPU_SUSPENDED, GPUD_GPU_RUNNING, GPUD_GPU_QUIESCING, GPUD_GPU_RESETTING, GPUD_GPU_FAILED };

struct gpud_display_plane_state {
    uint32_t plane_id, output_id, flags, format;
    uint32_t src_x, src_y, src_w, src_h;
    int32_t dst_x, dst_y;
    uint32_t dst_w, dst_h, alpha, reserved;
};
struct gpud_display_update {
    unsigned int kind, output_id;
    unsigned long long cookie, sequence, timestamp_ns, generation;
    unsigned long long refresh_ns;
    unsigned int flags, hud_latched, direct;
    int result;
    unsigned long long token;
};
#define GPUD_HUD_DEFERRED 1
#define GPUD_HUD_SYNC 2
#define GPUD_DISPLAY_HUD_SHOWN 1
#define GPUD_DISPLAY_HUD_NONE 2
#define GPUD_DISPLAY_ACQUIRE_UNRECOVERED 1U
#define GPUD_DRIVER_SCANOUT_KEPT 1
struct gpud_display_hud {
    unsigned int width, height, front, reserved;
    unsigned int ports[2];
};
struct gpud_display_state {
    unsigned int output_id, enabled, count, flags;
    unsigned long long cookie;
    struct gpud_display_mode mode;
    const struct gpud_display_plane_state *planes;
    const unsigned int *ports;
    const struct gpud_surface *surfaces;
    const struct gpud_display_hud *hud;
};
struct gpud_display_ops {
    const char *name;
    unsigned long long (*generation)(void);
    int (*outputs)(unsigned int index, struct gpud_display_output *output, unsigned int *count, unsigned long long *generation);
    int (*planes)(unsigned int first, struct gpud_display_plane *planes, unsigned int *count);
    int (*check)(const struct gpud_display_state *state, void **prepared);
    void (*discard)(void *prepared);
    int (*commit)(const struct gpud_display_state *state, void *prepared);
    int (*hud_swap)(unsigned int output, unsigned int index);
    int (*poll)(struct gpud_display_update *update);
    int (*close)(void);
    int (*vblank)(unsigned int output, unsigned long long *sequence, unsigned long long *timestamp, unsigned long long *refresh);
    int (*vblank_arm)(unsigned int output, unsigned long long target, unsigned int source);
    void (*evict)(unsigned int identity);
    int (*acquire)(unsigned int flags);
    void (*owned)(void);
    int (*retired)(unsigned long long token);
    void (*stats)(struct gpud_display_stats *stats);
};

struct gpud_driver_display {
    const struct gpud_display_ops *ops;
    int (*start)(void);
    int (*stop)(void);
    unsigned long long capabilities;
};

#define GPUD_DRIVER_CLOCK_PRESETS 32U
struct gpud_driver_clock {
    unsigned long long rate_hz, minimum_hz, maximum_hz, request_hz;
    unsigned int count, flags;
    unsigned long long presets[GPUD_DRIVER_CLOCK_PRESETS];
};

struct gpud_driver_gpu_info {
    unsigned int target;
    unsigned long long family, capabilities;
    struct gpud_gpu_backend_info backend;
};

struct gpud_gpu_surface_ref {
    unsigned int port, identity;
    unsigned long long size;
};

enum { GPUD_GPU_RESUME_RESET=1U, GPUD_GPU_RESUME_LOST=2U };
struct gpud_driver_gpu {
    int (*initialize)(void);
    int (*open)(unsigned int client_class, struct gpud_gpu_account *account, void **session);
    int (*call)(void *session, struct gpud_gpu_call *call, const struct gpud_gpu_surface_ref *surface,
        const unsigned int *timeline_ports, struct gpud_gpu_result_data *reply);
    void (*cancel)(void *session);
    int (*poll)(void *session, unsigned long long *job, unsigned long long *cookie, int *result);
    void (*publish_outputs)(void *session);
    int (*idle)(void *session);
    int (*close)(void *session);
    int (*collect)(void);
    int (*quiet)(void);
    unsigned long long (*maintenance_due)(unsigned long long now);
    unsigned long long (*input_due)(void);
    void (*check_inputs)(void *session);
    int (*shutdown)(void);
    void (*stats)(struct gpud_gpu_stats *stats);
    int (*wait_begin)(void *session, unsigned int handle, void **wait);
    int (*wait_ready)(void *wait);
    void (*wait_end)(void *wait);
    int (*state_set)(unsigned int state, int error);
    int (*device_error)(void);
    int (*suspend)(unsigned long long deadline);
    int (*resume)(unsigned int flags);
    int (*info)(struct gpud_driver_gpu_info *info);
    int (*private_check)(const struct gpud_gpu_call *call);
};

#define GPUD_DRIVER_ROLE_DISPLAY 1U
#define GPUD_DRIVER_ROLE_GPU 2U
struct gpud_driver {
    unsigned int abi, size;
    const char *name;
    unsigned int roles;
    int priority;
    int (*probe)(unsigned int role);
    int (*runtime_start)(void);
    int (*runtime_stop)(void);
    int (*graphics_start)(void);
    int (*graphics_stop)(void);
    int (*graphics_ready)(void);
    void (*thread_exit)(void);
    int (*error)(int error);
    int (*command)(int argc, char **argv);
    const struct gpud_driver_display *displays;
    unsigned int display_count;
    void (*console_quiesce)(void);
    int (*console_status)(unsigned int *outputs);
    int (*console_check)(unsigned int *outputs);
    int (*console_waiting)(void);
    unsigned long long (*console_short_count)(void);
    void (*console_defer)(int defer);
    int (*console_pending)(void);
    const struct gpud_driver_gpu *gpu;
    int (*command_check)(int argc, char **argv);
    const char *group;
    unsigned int minor;
    int (*clock_get)(struct gpud_driver_clock *clock);
    int (*clock_set)(unsigned long long rate_hz);
};
#define GPUD_DRIVER_V1_SIZE (offsetof(struct gpud_driver, gpu) + sizeof(void *))

const struct gpud_driver *gpud_driver_entry(unsigned int abi);
#ifdef __cplusplus
}
#endif
#endif
