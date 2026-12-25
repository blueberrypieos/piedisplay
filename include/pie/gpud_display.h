/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
/* Define GPUD_NO_MACH_MESSAGES to leave out the Mach message layouts. */
#ifndef PIE_GPUD_DISPLAY_H
#define PIE_GPUD_DISPLAY_H
#include <stdint.h>
#ifndef GPUD_NO_MACH_MESSAGES
#include <mach/mach.h>
#ifdef __MACH__
#include <errno.h>
#include <servers/bootstrap.h>
#include <string.h>
#include <sys/types.h>
#endif
#endif
#define GPUD_DISPLAY_SERVICE "com.blueberrypieos.system.gpud.display"
#define GPUD_DISPLAY_VERSION 1U
#define GPUD_DISPLAY_MAX_OUTPUTS 8U
#define GPUD_DISPLAY_MAX_PLANES 8U
#define GPUD_DISPLAY_MAX_FORMATS 16U
#define GPUD_DISPLAY_MAX_MODES 128U
#define GPUD_DISPLAY_MAX_EDID 4096U
#define GPUD_DISPLAY_MAX_BUFFERS 256U
#define GPUD_DISPLAY_BUFFER_BYTES (128ULL * 1024 * 1024)
#define GPUD_DISPLAY_EVENT_PORT 0U
#define GPUD_DISPLAY_SURFACE_PORT 1U
#define GPUD_DISPLAY_ACQUIRE_PORT 2U
#define GPUD_DISPLAY_RELEASE_PORT (GPUD_DISPLAY_ACQUIRE_PORT + GPUD_DISPLAY_MAX_PLANES)
#define GPUD_DISPLAY_PORTS (GPUD_DISPLAY_RELEASE_PORT + 1U)
#define GPUD_DISPLAY_REQUEST_ID 0x50494530
#define GPUD_DISPLAY_REPLY_ID 0x50494531
#define GPUD_DISPLAY_EVENT_ID 0x50494532
#define GPUD_DISPLAY_CAP_ATOMIC 1ULL
#define GPUD_DISPLAY_CAP_SURFACES 2ULL
#define GPUD_DISPLAY_CAP_VBLANK 4ULL
#define GPUD_DISPLAY_CAP_HOTPLUG 8ULL
#define GPUD_DISPLAY_CAP_AVAILABLE 32ULL
#define GPUD_DISPLAY_CAP_TIMELINES 64ULL
#define GPUD_DISPLAY_CAP_COPY 128ULL
#define GPUD_DISPLAY_CAP_PLANES 256ULL
#define GPUD_DISPLAY_CAP_HUD 512ULL
#define GPUD_DISPLAY_CAP_LAYOUTS 1024ULL
#define GPUD_DISPLAY_FOURCC_XRGB8888 0x34325258U
#define GPUD_DISPLAY_FOURCC_ARGB8888 0x34325241U
#define GPUD_DISPLAY_FOURCC_RGB565 0x36314752U
#define GPUD_DISPLAY_MOD_LINEAR 0ULL
#define GPUD_DISPLAY_TEST_ONLY 1U
#define GPUD_DISPLAY_ALLOW_MODESET 2U
#define GPUD_DISPLAY_ALLOW_UNRECOVERED 1U
#define GPUD_DISPLAY_PLANE_RESERVED 1U
#define GPUD_DISPLAY_PLANE_CAN_SCALE 2U
#define GPUD_DISPLAY_PLANE_CAN_ALPHA 4U
#define GPUD_DISPLAY_PLANE_CPU_READ 8U
#define GPUD_DISPLAY_STATE_DIRECT 1U
#define GPUD_DISPLAY_STATE_MATRIX_SHIFT 4U
#define GPUD_DISPLAY_STATE_MATRIX_MASK 0x70U
#define GPUD_DISPLAY_STATE_MATRIX_BT601 0x10U
#define GPUD_DISPLAY_STATE_MATRIX_BT709 0x20U
#define GPUD_DISPLAY_STATE_MATRIX_BT2020 0x30U
#define GPUD_DISPLAY_STATE_RANGE_FULL 0x80U
#define GPUD_DISPLAY_PRESENT_COPY 1U
#define GPUD_DISPLAY_PRESENT_TARGET_MISSED 2U
#define GPUD_DISPLAY_RECOVERY_NONE 0U
#define GPUD_DISPLAY_RECOVERY_CONSOLE 1U
enum gpud_display_result {
    GPUD_DISPLAY_OK=0, GPUD_DISPLAY_EPERM=1, GPUD_DISPLAY_ENOENT=2,
    GPUD_DISPLAY_EIO=5, GPUD_DISPLAY_E2BIG=7, GPUD_DISPLAY_ENOMEM=12,
    GPUD_DISPLAY_EACCES=13, GPUD_DISPLAY_EBUSY=16, GPUD_DISPLAY_ENODEV=19,
    GPUD_DISPLAY_EINVAL=22, GPUD_DISPLAY_ENOSPC=28, GPUD_DISPLAY_ENOTSUP=45,
    GPUD_DISPLAY_ESTALE=70, GPUD_DISPLAY_EVERSION=93, GPUD_DISPLAY_ETIMEDOUT=110, GPUD_DISPLAY_ECANCELED=125
};
enum gpud_display_opcode {
    GPUD_DISPLAY_HELLO=1, GPUD_DISPLAY_ACQUIRE, GPUD_DISPLAY_RELEASE,
    GPUD_DISPLAY_GET_RESOURCES, GPUD_DISPLAY_GET_OUTPUT,
    GPUD_DISPLAY_BUFFER_IMPORT, GPUD_DISPLAY_BUFFER_RELEASE, GPUD_DISPLAY_ATOMIC,
    GPUD_DISPLAY_VBLANK_ARM, GPUD_DISPLAY_GET_VBLANK, GPUD_DISPLAY_GET_STATS,
    GPUD_DISPLAY_HUD_SET, GPUD_DISPLAY_HUD_GET, GPUD_DISPLAY_AUTHORIZE,
    GPUD_DISPLAY_MODE_GET, GPUD_DISPLAY_MODE_SET
};
enum gpud_display_plane_type {
    GPUD_DISPLAY_PLANE_PRIMARY=1, GPUD_DISPLAY_PLANE_OVERLAY, GPUD_DISPLAY_PLANE_HUD
};
enum gpud_display_event_kind {
    GPUD_DISPLAY_VBLANK=1, GPUD_DISPLAY_PRESENTED, GPUD_DISPLAY_DISCARDED,
    GPUD_DISPLAY_HOTPLUG, GPUD_DISPLAY_REVOKED, GPUD_DISPLAY_BUFFER_IDLE
};
enum gpud_display_takeback_reason {
    GPUD_DISPLAY_RELEASED=1, GPUD_DISPLAY_CLIENT_DIED,
    GPUD_DISPLAY_SERVER_STOPPING, GPUD_DISPLAY_EVENT_OVERFLOW
};
/* Timings are in pixels and lines. Clock is kHz. flags holds 1 and 2 for
 * positive and negative horizontal sync, 4 and 8 for positive and negative
 * vertical sync, 16 for interlace and 32 for double scan. Connection is
 * 1 connected, 2 disconnected, 3 unknown. A copy output has clock and
 * refresh zero. GET_OUTPUT returns the complete mode list or extended
 * ENOSPC with the required mode_count and edid_length. Never use a
 * truncated list. IDs remain valid only in their resource generation.
 * The list holds only modes the service accepts. type is a bit set. 32
 * marks a user-defined mode and 64 a mode the display driver made. Only
 * the mode the service would choose carries GPUD_DISPLAY_MODE_PREFERRED.
 * An output that is not scanning out reports the mode the display keeps
 * as current_mode when the service knows it, otherwise zero.
 */
#define GPUD_DISPLAY_MODE_PREFERRED 8U
struct gpud_display_mode {
    uint32_t clock;
    uint16_t hdisplay, hsync_start, hsync_end, htotal, hskew;
    uint16_t vdisplay, vsync_start, vsync_end, vtotal, vscan;
    uint32_t vrefresh, flags, type;
    char name[32];
};
struct gpud_display_output {
    uint32_t id, connection, enabled, mode_count, edid_length, reserved;
    char name[32];
    struct gpud_display_mode current_mode;
    struct gpud_display_mode modes[GPUD_DISPLAY_MAX_MODES];
    uint8_t edid[GPUD_DISPLAY_MAX_EDID];
};

struct gpud_display_format { uint32_t fourcc, reserved; uint64_t modifier; };
/* possible_outputs contains output_count output IDs for this plane. Scaling
 * limits are unsigned 16.16 ratios of destination size to source size.
 * Format pairs are exact. ATOMIC returns EINVAL for a buffer whose format and
 * modifier are not in the list of its plane. ARGB8888 uses premultiplied alpha. A reserved
 * HUD plane cannot be named in ATOMIC. Missing overlays are optional.
 */
struct gpud_display_plane {
    uint32_t id, type, flags, zpos;
    uint32_t output_count, format_count, max_width, max_height;
    uint32_t min_scale, max_scale, min_alpha, max_alpha;
    uint32_t possible_outputs[GPUD_DISPLAY_MAX_OUTPUTS];
    char name[16];
    struct gpud_display_format formats[GPUD_DISPLAY_MAX_FORMATS];
};
/* The layout must equal the layout of the IOSurface, plane by plane. Offsets
 * count from the start of the surface. The first plane is at offset 0 and the
 * others at multiples of 4096. Linear pitches are multiples of 64. All unused
 * offsets and pitches must be zero. Each plane must fit in the IOSurface
 * allocation. Page-aligned trailing padding is accepted and the full
 * allocation is charged. Layout is immutable until release.
 * One client plane must list the format and modifier. Send a buffer with
 * several planes or a modifier only when HELLO reports
 * GPUD_DISPLAY_CAP_LAYOUTS. Otherwise the service returns EINVAL.
 */
struct gpud_display_buffer_layout {
    uint32_t width, height, fourcc, plane_count;
    uint64_t modifier, offsets[4];
    uint32_t pitches[4];
};
/* Coordinates are pixels. Each acquire_value pairs with the matching
 * acquire port descriptor. Zero means no acquire point and requires a
 * null descriptor. Every plane in this complete output state names one
 * imported buffer. Unlisted client planes are disabled. Global alpha
 * is 0..65535. There are no per-plane completion cookies.
 * flags holds GPUD_DISPLAY_STATE_* bits. For a Y'CbCr buffer they also name
 * the matrix and the range. Matrix 0 means BT.709. The range is limited
 * unless GPUD_DISPLAY_STATE_RANGE_FULL is set. The service does not read
 * these from the IOSurface, so pass the values of the surface. It returns
 * EINVAL for these bits with another buffer or without
 * GPUD_DISPLAY_CAP_LAYOUTS.
 */
struct gpud_display_atomic_plane {
    uint32_t plane_id, buffer, flags, alpha;
    uint32_t src_x, src_y, src_w, src_h;
    int32_t dst_x, dst_y;
    uint32_t dst_w, dst_h;
    uint64_t acquire_value;
};
struct gpud_display_atomic {
    uint32_t output_id, enabled, plane_count, reserved;
    struct gpud_display_mode mode;
    uint32_t pad;
    uint64_t cookie, target_sequence, release_value;
    struct gpud_display_atomic_plane planes[GPUD_DISPLAY_MAX_PLANES];
};
/* A mode setting names a mode by width, height and vrefresh. flags holds
 * GPUD_DISPLAY_SETTING_INTERLACE for an interlaced mode. All zero means auto.
 * A mode request names an output by its NUL-terminated output name, made of
 * letters, digits, '.', '_' and '-', or by index in the service's output
 * order.
 */
#define GPUD_DISPLAY_SETTING_INTERLACE 16U
struct gpud_display_mode_setting { uint32_t width, height, refresh, flags; };
struct gpud_display_mode_request { char output[32]; uint32_t index, reserved; struct gpud_display_mode_setting mode; };
struct gpud_display_stats {
    uint64_t presented, missed_sequences, latch_latency_ns, max_latch_latency_ns;
    uint64_t hud_swaps, hud_failures, hud_deferrals, discarded, buffer_bytes;
    uint64_t underflows, missed_windows, spurious_interrupts, retiring;
    uint64_t console_unavailable, console_short;
};
#ifndef GPUD_NO_MACH_MESSAGES
/* Native arm64 Mach ABI. Every request has exactly this size, is complex,
 * and carries GPUD_DISPLAY_PORTS port descriptors plus a send-once reply.
 * Use COPY_SEND for transferred send rights. The server consumes its
 * received references. All unused bytes and ports must be zero.
 *
 * HELLO, discovery and AUTHORIZE use the bootstrap service. Only effective
 * UID 0 may send AUTHORIZE. Set data.authorize.pid to a positive PID to
 * select a running process by its PID. Set it to zero to clear the
 * selection. Use zero flags, generation and port names.
 * AUTHORIZE returns a base reply. The current owner keeps its session.
 *
 * ACQUIRE uses the bootstrap service with ports[EVENT_PORT] naming a
 * bounded event receive queue. Root may acquire at any time the display
 * is free. Other callers must belong to video and have the selected PID.
 * The first successful ACQUIRE fixes the PID version: later ones must come
 * from the same process image. At startup and after a clear they receive
 * EACCES. The authorizer clears the selection before it reaps the process,
 * so the PID can't pass to another process while it is selected.
 * ACQUIRE returns a server-allocated session send
 * right. Send every owner operation to that port. Keep that right alive:
 * loss of its final sender revokes the session through no-senders. Audit
 * identity must match the acquisition. There is one display owner.
 * Request MACH_NOTIFY_DEAD_NAME on the returned session send right. Receive
 * it on the event queue while waiting or holding an idle session. Validate
 * the kernel audit trailer and release the notification's extra dead-name
 * reference. Session death is terminal. Stop RPCs and waits immediately.
 * Cancel the request before dropping a live session right. RELEASE ends the
 * session even when console recovery fails. A queued death notice after
 * RELEASE is expected and must still release its extra reference.
 * Session IDs and buffer handles start from a new value in every daemon
 * instance. A buffer handle is unique only together with its session_id.
 * After the service dies, drain the event queue or use a new event port,
 * and drop events whose session_id is not the current one.
 *
 * HELLO reports capabilities, recovery, limits, and monotonic nanosecond
 * clock semantics. Timestamps are Mach absolute uptime converted to
 * nanoseconds with mach_timebase_info. If recovery is NONE, ACQUIRE needs ALLOW_UNRECOVERED.
 * RELEASE ends ownership immediately. Its result and recovery_result
 * report the console recovery attempt. Session rights are invalid after
 * RELEASE or REVOKED. Death also cancels pending work.
 *
 * GET_RESOURCES pages planes using first and count, with count 1..8. Every
 * page repeats all output IDs, the total plane count, and a next cursor.
 * Generation zero starts enumeration. Subsequent pages and GET_OUTPUT,
 * BUFFER_IMPORT and ATOMIC must carry the exact returned generation.
 * ESTALE requires re-enumeration. GET_OUTPUT names an output ID.
 *
 * BUFFER_IMPORT uses ports[SURFACE_PORT] and layout. It validates before
 * caching and returns a session handle. BUFFER_RELEASE drops that handle.
 * Queued, submitted and on-screen references keep the backing alive.
 * BUFFER_IDLE names a handle that has left scanout on every output and
 * has no queued or submitted uses. That event establishes safe reuse.
 * Copy reads each buffer once, when the commit is presented. The buffer then
 * leaves scanout at once, and BUFFER_IDLE follows when it has no queued or
 * submitted uses. Reuse after BUFFER_IDLE is safe without the release point.
 * A released handle remains meaningful only in outstanding events.
 *
 * ATOMIC is one complete output state. ALLOW_MODESET is required for a
 * changed mode or enable state. TEST_ONLY uses the same validation but
 * retains no buffers or points and makes no display change. Finish CPU
 * writes with IOSurfaceUnlock before sending. Per-plane acquire ports
 * start at ACQUIRE_PORT. The one release timeline uses RELEASE_PORT.
 * Its value must be nonzero with a port, otherwise zero. It is completed
 * once a later commit has replaced this one on its output and the replaced
 * scene has retired, even when the later commit shows some of the same
 * buffers. Copy also completes it only when a later commit is presented, or
 * at RELEASE or death, not when its own copy finishes. Every discard fails it. A discarded unsubmitted commit fails it at once. A discard after submission gives
 * no retirement guarantee when recovery fails. A release point needs
 * pieosurface 4. With an older kernel extension ATOMIC returns ENOTSUP. Reached release points establish
 * retirement. They do not establish valid GPU content. Only one client commit
 * may be waiting or submitted per output. A second gets EBUSY. The server queues nothing behind it.
 * ATOMIC also returns EBUSY when an acquire point is not yet pending, when
 * the release timeline has a pending value that no commit promised, and while
 * all four retiring scenes are in use. ENOSPC means a server table or kernel
 * resource is full: the acquire notifications, the timeline references, a
 * timeline lookup, the output table when a third output ID is used, or the
 * routes of a driver display.
 * Targets require an already active output. A nonzero target_sequence
 * is the earliest eligible hardware sequence.
 * If the checked state changes while acquire points wait, the commit is
 * checked again when its points are reached. A commit on another output
 * does not discard it unless that check fails. A failed check or a new
 * generation discards it with ESTALE. Fetch resources and retry.
 * A late acquire presents at the next eligible sequence and sets
 * PRESENT_TARGET_MISSED. Copy rejects targets and has no vblank guarantee.
 *
 * Each accepted ATOMIC produces PRESENTED or DISCARDED with its cookie.
 * During rkvop wake, RELEASE can return EBUSY while the server restores
 * the console and defers native release. Copy can also defer recovery.
 * REVOKED reports the same result. For submitted buffers, use their
 * release timeline points to confirm retirement.
 * Discovery and ACQUIRE return EBUSY during recovery. Retry HELLO on
 * the bootstrap service while it returns EBUSY with
 * GPUD_DISPLAY_CAP_AVAILABLE set. A successful HELLO confirms recovery.
 * ACQUIRE starts a new session.
 * Failure of the native release itself, including EBUSY, clears
 * GPUD_DISPLAY_CAP_AVAILABLE and retains backing until a fresh daemon
 * connection succeeds.
 * Successful release discards waiting commits before REVOKED. Queue
 * overflow revokes the owner on the first failed send, including VBLANK
 * and HOTPLUG. REVOKED or session-port death gives final cancellation.
 * Failed recovery gives no backing-retirement guarantee.
 * PRESENTED includes hardware sequence, monotonic timestamp, refresh_ns
 * and flags. Copy completion has PRESENT_COPY, the kernel copy sequence,
 * refresh zero and the completion timestamp. Synchronous CPU copying has
 * finished. It does not prove panel
 * presentation or tear-free output. A hardware release point waits for the
 * scanout retirement of its own commit. Events are bounded. A failed event send
 * revokes ownership. HOTPLUG coalesces to the latest generation.
 *
 * VBLANK_ARM names an output and earliest sequence, zero meaning next.
 * One VBLANK consumes the arm. There is no periodic vblank stream.
 * GET_VBLANK synchronously reads the last sequence and timestamp.
 * GET_STATS and HUD_SET/GET require the owner or a client with effective UID 0.
 * Statistics are always collected. hud_deferrals counts swaps postponed
 * while a client commit is pending or its worker is unfinished. Such a
 * deferral is not a swap failure. HUD_GET visible counts latched outputs.
 * underflows, missed_windows, spurious_interrupts and retiring are the
 * display engine's counters where the kernel reports them, else zero.
 * console_unavailable is 1 while the driver console has no canvas because the
 * display memory pool is short. The display is still offered to an owner.
 * console_short counts console setups refused for display memory.
 * For copy, visible means HUD copying finished. It gives no panel guarantee.
 * HUD_SET carries enabled 0 or 1. The reserved plane stays enabled with
 * transparent content when hidden. HUD content never occupies a client
 * commit slot. No operation implicitly acquires a session.
 *
 * MODE_GET and MODE_SET use the bootstrap service with generation zero.
 * They carry data.mode. Any local user may send MODE_GET with
 * data.mode.index and every other field zero. It returns a
 * gpud_display_setting_reply with the output at that index, the output
 * count and the saved setting of that output, all zero for auto. The output
 * holds no EDID. ENOENT means index is not below the output count. Only
 * effective UID 0 may send MODE_SET, others receive EPERM. It carries
 * data.mode.output and data.mode.mode with index zero. A mode other than
 * auto must be listed by that connected output, else EINVAL. The service
 * keeps one setting per output name across restarts. EIO means it was not
 * saved. On an output that lists its saved mode, GET_OUTPUT and MODE_GET
 * mark only that mode GPUD_DISPLAY_MODE_PREFERRED. While no owner holds the
 * display, GET_OUTPUT reports current_mode zero on an output whose
 * current_mode is not its preferred mode and which has a saved mode or had
 * its setting changed since the service started. A running owner keeps its
 * mode until it commits a new one or a new owner starts.
 */
struct gpud_display_request {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t ports[GPUD_DISPLAY_PORTS];
    uint32_t version, opcode, flags, reserved;
    uint64_t request_id, generation;
    union {
        struct { uint32_t first, count; } resources;
        struct { uint32_t id; } output;
        struct gpud_display_buffer_layout layout;
        struct { uint32_t handle; } buffer;
        struct gpud_display_atomic atomic;
        struct { uint32_t output_id, reserved; uint64_t sequence; } vblank;
        struct { uint32_t enabled; } hud;
        struct { int32_t pid; } authorize;
        struct gpud_display_mode_request mode;
    } data;
};
/* All replies are complex with one descriptor, null except on successful
 * ACQUIRE. Take ownership of its received session right before destroying
 * the reply. request_id and opcode echo the request. Base replies use this
 * exact size. Successful discovery, BUFFER_IMPORT, GET_VBLANK, HUD and
 * statistics replies and ENOSPC GET_OUTPUT use the corresponding extended
 * shape: gpud_display_buffer_reply for BUFFER_IMPORT,
 * gpud_display_vblank_reply for GET_VBLANK and gpud_display_setting_reply
 * for MODE_GET. Errors otherwise use
 * the base size. recovery_result is a positive errno from restoration.
 */
struct gpud_display_reply {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t session;
    uint32_t version, opcode, result, recovery;
    uint64_t request_id, generation, session_id, capabilities;
    uint32_t max_outputs, max_planes, max_buffers, recovery_result;
    uint64_t buffer_byte_limit;
};
struct gpud_display_resources_reply {
    struct gpud_display_reply reply;
    uint32_t output_count, plane_count, first, count, next, reserved;
    uint32_t outputs[GPUD_DISPLAY_MAX_OUTPUTS];
    struct gpud_display_plane planes[GPUD_DISPLAY_MAX_PLANES];
};
struct gpud_display_output_reply { struct gpud_display_reply reply; struct gpud_display_output output; uint32_t reserved; };
struct gpud_display_stats_reply { struct gpud_display_reply reply; struct gpud_display_stats stats; };
struct gpud_display_hud_reply { struct gpud_display_reply reply; uint32_t enabled, visible; };
struct gpud_display_buffer_reply { struct gpud_display_reply reply; uint32_t handle, reserved; uint64_t bytes; };
struct gpud_display_vblank_reply { struct gpud_display_reply reply; uint64_t sequence, timestamp_ns, refresh_ns; };
struct gpud_display_setting_reply {
    struct gpud_display_reply reply;
    uint32_t index, count;
    struct gpud_display_mode_setting saved;
    struct gpud_display_output output;
};
struct gpud_display_event {
    mach_msg_header_t header;
    uint32_t version, kind;
    uint64_t session_id, cookie, timestamp_ns, sequence, generation, refresh_ns;
    uint32_t output_id, reason, result, flags, buffer, reserved;
};
#ifdef __MACH__
static inline void gpud_display_request_init(struct gpud_display_request *r,uint32_t opcode)
{
    memset(r,0,sizeof(*r));
    r->version=GPUD_DISPLAY_VERSION;
    r->opcode=opcode;
    r->body.msgh_descriptor_count=GPUD_DISPLAY_PORTS;
    for (unsigned int i=0;i<GPUD_DISPLAY_PORTS;i++) {
        r->ports[i].type=MACH_MSG_PORT_DESCRIPTOR;
        r->ports[i].disposition=MACH_MSG_TYPE_COPY_SEND;
    }
}
static inline int gpud_display_exchange(mach_port_t port,struct gpud_display_request *r,
    struct gpud_display_reply *b,mach_msg_size_t capacity)
{
    mach_port_t response=MACH_PORT_NULL;
    if (mach_port_allocate(mach_task_self(),MACH_PORT_RIGHT_RECEIVE,&response)) return -EIO;
    r->header.msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,MACH_MSG_TYPE_MAKE_SEND_ONCE)|MACH_MSGH_BITS_COMPLEX;
    r->header.msgh_size=sizeof(*r);
    r->header.msgh_remote_port=port;
    r->header.msgh_local_port=response;
    r->header.msgh_id=GPUD_DISPLAY_REQUEST_ID;
    kern_return_t error=mach_msg(&r->header,MACH_SEND_MSG|MACH_SEND_TIMEOUT,sizeof(*r),0,MACH_PORT_NULL,5000,MACH_PORT_NULL);
    if (!error) error=mach_msg(&b->header,MACH_RCV_MSG|MACH_RCV_TIMEOUT,0,capacity,response,5000,MACH_PORT_NULL);
    mach_port_mod_refs(mach_task_self(),response,MACH_PORT_RIGHT_RECEIVE,-1);
    if (error) return -EIO;
    if (b->header.msgh_id!=GPUD_DISPLAY_REPLY_ID || b->header.msgh_size<sizeof(*b) ||
        !(b->header.msgh_bits&MACH_MSGH_BITS_COMPLEX) || b->body.msgh_descriptor_count!=1 ||
        b->session.type!=MACH_MSG_PORT_DESCRIPTOR || b->version!=GPUD_DISPLAY_VERSION ||
        b->opcode!=r->opcode || b->request_id!=r->request_id) {
        mach_msg_destroy(&b->header);
        return -EIO;
    }
    return 0;
}
/* gpud_display_authorize returns zero on success, a display result on
 * refusal or a negative errno for a local error. Pass zero to clear.
 */
static inline int gpud_display_authorize(pid_t pid)
{
    if (pid<0) return -EINVAL;
    mach_port_t service=MACH_PORT_NULL;
    if (bootstrap_look_up(bootstrap_port,GPUD_DISPLAY_SERVICE,&service)) return -EIO;
    struct gpud_display_request r;
    gpud_display_request_init(&r,GPUD_DISPLAY_AUTHORIZE);
    r.request_id=1;
    r.data.authorize.pid=pid;
    struct { struct gpud_display_reply reply; mach_msg_max_trailer_t trailer; } message;
    int error=gpud_display_exchange(service,&r,&message.reply,sizeof(message));
    mach_port_deallocate(mach_task_self(),service);
    if (error) return error;
    int result=message.reply.header.msgh_size==sizeof(message.reply) && !message.reply.session.name ?
        (int)message.reply.result : -EIO;
    mach_msg_destroy(&message.reply.header);
    return result;
}
#endif
#endif
#endif
