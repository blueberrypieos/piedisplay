/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */

#include <IOKit/IODataQueueClient.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "gpud_darwin.h"
#include "gpud.h"
#include "gpud_trace.h"
#include "gpud_gpu_memory.h"
#include "gpud_gpu_backend.h"
#include "pie/gpud_gpu.h"
#include "gpud_loop.h"
#include "gpud_gpu_suspend.h"
#include "gpud_platform_private.h"
#include "gpud_driver_host.h"

struct slow_interrupt {
    unsigned int index;
    int busy_index;
    uint64_t busy_count, busy_begin_ns, busy_end_ns;
    uint64_t count, event_ns, latency, dequeue, lock, handler, ack, masked;
    struct gpud_io_timing io;
};
#define SLOW_INTERRUPT_LIMIT 128
static struct slow_interrupt slow_interrupts[SLOW_INTERRUPT_LIMIT];
static uint64_t slow_count;
struct interrupt {
    PIEGfxInterrupt info;
    pthread_mutex_t control_lock;
    void (*handler)(void *);
    void *argument;
    const void *owner;
    unsigned int running;
    int enabled, power_saved, power_taken, gpu;
    uint64_t accept_after, stale;
    uint64_t samples, sum, minimum, maximum, observed, at_least_1ms;
    uint64_t dequeue_max, lock_max, handler_max, ack_max, masked_max;
    uint64_t metadata_max, scanout_max, read_rpc_max, write_rpc_max;
    uint64_t worst_cost;
    struct slow_interrupt worst;
    uint64_t period_events, period_handler, period_ack, period_undelivered;
};
static struct interrupt *interrupts;
static unsigned int interrupt_count, irq_errors;
static unsigned int control_count;
static pthread_mutex_t irq_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t irq_changed = PTHREAD_COND_INITIALIZER;
#define IRQ_BUSY_LIMIT 128
#define IRQ_REPORT_LIMIT 128
struct irq_period {
    unsigned int index;
    uint64_t events, handler, ack, undelivered;
};
struct irq_busy {
    uint64_t begin, end, count;
    unsigned int index;
};
struct irq_receiver {
    io_connect_t client;
    mach_port_t notification;
    IODataQueueMemory *queue;
    mach_vm_address_t address;
    int stopping,finished,started;
    struct irq_busy busy[IRQ_BUSY_LIMIT];
    unsigned int busy_next,busy_count,role;
    int stats;
    unsigned int thread;
    struct gpud_stats_cpu cpu;
    uint64_t period_wakes, period_events;
};
static struct irq_receiver receivers[2];
static int started;
static mach_timebase_info_data_t interrupt_timebase;
static uint64_t notifications, empty_wakes;
static uint64_t gpu_resets,gpu_resume_resets;
static unsigned long long clock_busy_events;
static __thread unsigned int gpu_resume_scope;
static unsigned int gpu_power_last=3;
static pthread_mutex_t power_lock = PTHREAD_MUTEX_INITIALIZER;

static uint64_t interrupt_ns(uint64_t ticks)
{
    return (uint64_t)((__uint128_t)ticks * interrupt_timebase.numer / interrupt_timebase.denom);
}
static int queue_available(IODataQueueMemory *memory)
{
    uint32_t head = __atomic_load_n(&memory->head, __ATOMIC_RELAXED);
    uint32_t tail = __atomic_load_n(&memory->tail, __ATOMIC_ACQUIRE);
    return head != tail;
}
static void wake_interrupt_receiver(struct irq_receiver *receiver)
{
    if (!receiver->notification) return;
    mach_msg_header_t message={.msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND,0),
        .msgh_size=sizeof(message),.msgh_remote_port=receiver->notification};
    if (mach_msg(&message,MACH_SEND_MSG|MACH_SEND_TIMEOUT,sizeof(message),0,MACH_PORT_NULL,0,MACH_PORT_NULL))
        mach_msg_destroy(&message);
}

static kern_return_t interrupt_method(unsigned int method, unsigned int index)
{
    unsigned int role=interrupts[index].gpu?GPUD_DEVICE_GPU:GPUD_DEVICE_DISPLAY;
    if (gpud_device_error(role) && (role!=GPUD_DEVICE_GPU || method!=kPIEGfxDisableInterrupt)) return kIOReturnNotReady;
    uint64_t scalar = index;
    kern_return_t error = IOConnectCallScalarMethod(interrupts[index].gpu?gpud_connection():gpud_display_connection(), method, &scalar, 1, NULL, NULL);
    if (error) {
        fprintf(stderr, "pie-gpud: interrupt method=%u index=%u result=%#x expected=0\n", method, index, error);
        if (error!=kIOReturnNotReady && !gpud_platform_io_fail(-EIO)) __atomic_add_fetch(&irq_errors, 1, __ATOMIC_RELAXED);
    }
    return error;
}
void *gpud_irq_attach_index(unsigned int index, void (*fn)(void *), void *argument)
{
    pthread_mutex_lock(&irq_lock);
    struct interrupt *line = index < interrupt_count && interrupts[index].info.size ? &interrupts[index] : NULL;
    if (line && line->handler) line = NULL;
    if (line) { line->handler = fn; line->argument = argument; line->owner = gpud_thread_owner(); }
    pthread_mutex_unlock(&irq_lock);
    return line;
}
int gpud_platform_irq_count(const char *path)
{
    int count = 0;
    pthread_mutex_lock(&irq_lock);
    for (unsigned int i = 0; i < interrupt_count; i++)
        if (interrupts[i].info.size && !strcmp(interrupts[i].info.nodePath, path)) count++;
    pthread_mutex_unlock(&irq_lock);
    return count;
}
void *gpud_platform_irq_attach(const char *path, int source, void (*fn)(void *), void *argument, const char *name)
{
    pthread_mutex_lock(&irq_lock);
    for (unsigned int i = 0; i < interrupt_count; i++) {
        struct interrupt *line = &interrupts[i];
        if (!strcmp(line->info.nodePath, path) && line->info.interruptIndex == (unsigned int)source && !line->handler) {
            line->argument = argument;
            line->owner = gpud_thread_owner();
            line->handler = fn;
            fprintf(stderr, "pie-gpud: IRQ %s path=%s source=%d queue_index=%u\n", name, path, source, i);
            pthread_mutex_unlock(&irq_lock);
            return line;
        }
    }
    pthread_mutex_unlock(&irq_lock);
    return NULL;
}
static int interrupt_enable(struct interrupt *line)
{
    pthread_mutex_lock(&line->control_lock);
    if (line->gpu && gpud_gpu_interrupts_wait()) {
        pthread_mutex_lock(&irq_lock);
        line->power_saved = 1;
        pthread_mutex_unlock(&irq_lock);
        int wait = gpud_gpu_interrupts_wait();
        pthread_mutex_lock(&irq_lock);
        if (!wait && line->power_saved) line->power_saved = 0;
        else wait = 1;
        pthread_mutex_unlock(&irq_lock);
        if (wait) {
            pthread_mutex_unlock(&line->control_lock);
            return 0;
        }
    }
    pthread_mutex_lock(&irq_lock);
    line->enabled = 1;
    pthread_mutex_unlock(&irq_lock);
    int error = interrupt_method(kPIEGfxEnableInterrupt, line->info.index);
    if (error) {
        pthread_mutex_lock(&irq_lock);
        line->enabled = 0;
        pthread_mutex_unlock(&irq_lock);
    }
    pthread_mutex_unlock(&line->control_lock);
    return error ? -EIO : 0;
}
void gpud_platform_irq_enable(void *handle) { (void)interrupt_enable(handle); }
static int interrupt_disable(struct interrupt *line)
{
    pthread_mutex_lock(&line->control_lock);
    pthread_mutex_lock(&irq_lock);
    line->enabled = 0;
    pthread_mutex_unlock(&irq_lock);
    int error = interrupt_method(kPIEGfxDisableInterrupt, line->info.index);
    pthread_mutex_unlock(&line->control_lock);
    return error ? -EIO : 0;
}
void gpud_platform_irq_disable(void *handle)
{
    struct interrupt *line = handle;
    if (line->gpu && gpud_gpu_interrupts_wait()) {
        pthread_mutex_lock(&irq_lock);
        line->power_saved = 0;
        pthread_mutex_unlock(&irq_lock);
    }
    (void)interrupt_disable(line);
}
void gpud_platform_irq_sync(void *handle)
{
    struct interrupt *line = handle;
    pthread_mutex_lock(&irq_lock);
    while (line->running) pthread_cond_wait(&irq_changed, &irq_lock);
    pthread_mutex_unlock(&irq_lock);
}
void gpud_platform_irq_detach(void *handle)
{
    gpud_platform_irq_disable(handle);
    gpud_platform_irq_sync(handle);
    pthread_mutex_lock(&irq_lock);
    ((struct interrupt *)handle)->handler = NULL;
    ((struct interrupt *)handle)->argument = NULL;
    pthread_mutex_unlock(&irq_lock);
}
static int interrupt_deliverable(struct interrupt *line, uint64_t timestamp)
{
    if (line->gpu && timestamp <= line->accept_after) { line->stale++; return 0; }
    return !gpud_device_error(line->gpu?GPUD_DEVICE_GPU:GPUD_DEVICE_DISPLAY) && line->enabled && line->handler;
}
static void interrupt_busy_find(const struct irq_receiver *receiver,uint64_t timestamp,
    struct slow_interrupt *slow)
{
    slow->busy_index=-1;
    for (unsigned int i=0;i<receiver->busy_count;i++) {
        const struct irq_busy *busy=&receiver->busy[(receiver->busy_next+IRQ_BUSY_LIMIT-1-i)%IRQ_BUSY_LIMIT];
        if (timestamp>=busy->begin && timestamp<busy->end) {
            slow->busy_index=(int)busy->index;
            slow->busy_count=busy->count;
            slow->busy_begin_ns=interrupt_ns(busy->begin);
            slow->busy_end_ns=interrupt_ns(busy->end);
            break;
        }
    }
}
static void interrupt_period(struct irq_receiver *receiver,uint64_t elapsed)
{
    struct irq_period seen[IRQ_REPORT_LIMIT];
    unsigned int count=0;
    pthread_mutex_lock(&irq_lock);
    unsigned int thread=receiver->started && !receiver->finished?receiver->thread:0;
    uint64_t events=receiver->period_events;
    receiver->period_events=0;
    for (unsigned int i=0;i<interrupt_count && count<IRQ_REPORT_LIMIT;i++) {
        struct interrupt *line=&interrupts[i];
        if (!line->period_events || line->gpu!=(int)receiver->role) continue;
        seen[count++]=(struct irq_period){i,line->period_events,line->period_handler,line->period_ack,line->period_undelivered};
        line->period_events=line->period_handler=line->period_ack=line->period_undelivered=0;
    }
    pthread_mutex_unlock(&irq_lock);
    uint64_t wakes=__atomic_exchange_n(&receiver->period_wakes,0,__ATOMIC_RELAXED);
    if (!thread || !elapsed) return;
    uint64_t used=gpud_stats_cpu_delta(&receiver->cpu,thread,gpud_stats_thread_cpu(thread));
    fprintf(stderr,"pie-gpud: irq receiver=%s elapsed_ns=%llu wake_hz=%.2f event_hz=%.2f cpu_percent=%.2f cpu_us_each=%.1f\n",
        receiver->role?"gpu":"display",(unsigned long long)elapsed,wakes*1e9/elapsed,
        events*1e9/elapsed,used*100.0/elapsed,events?used/1e3/events:0.0);
    for (unsigned int i=0;i<count;i++) {
        uint64_t handled=seen[i].events-seen[i].undelivered;
        fprintf(stderr,"pie-gpud: irq index=%u event_hz=%.2f handler_us_each=%.1f ack_us_each=%.1f undelivered=%llu\n",
            seen[i].index,seen[i].events*1e9/elapsed,handled?seen[i].handler/1e3/handled:0.0,
            seen[i].ack/1e3/seen[i].events,(unsigned long long)seen[i].undelivered);
    }
}
static void interrupt_report(unsigned long long elapsed)
{
    for (unsigned int role=0;role<2;role++) interrupt_period(&receivers[role],elapsed);
}
static void interrupt_thread(void *unused)
{
    struct irq_receiver *receiver=unused;
    IODataQueueMemory *queue=receiver->queue;
    mach_port_t notification=receiver->notification;
    int policy = gpud_platform_realtime_thread();
    fprintf(stderr, "pie-gpud: interrupt time-constraint policy result=%#x expected=0\n", policy);
    if (policy) __atomic_add_fetch(&irq_errors, 1, __ATOMIC_RELAXED);
    if (gpud_stats_enabled()) {
        pthread_mutex_lock(&irq_lock);
        receiver->thread = gpud_stats_thread_self();
        receiver->cpu = (struct gpud_stats_cpu){ receiver->thread, gpud_stats_thread_cpu(receiver->thread) };
        pthread_mutex_unlock(&irq_lock);
        receiver->stats = !gpud_stats_register(interrupt_report);
    }
    for (;;) {
        pthread_mutex_lock(&irq_lock);
        int stop = receiver->stopping;
        pthread_mutex_unlock(&irq_lock);
        if (stop) break;
        while (queue_available(queue)) {
            uint64_t busy_begin = mach_absolute_time();
            PIEGfxEvent event = {0};
            uint32_t size = sizeof(event);
            kern_return_t error = IODataQueueDequeue(queue, &event, &size);
            if (!error && size == sizeof(event) && receiver->role &&
                (event.index == kPIEGfxEventGPUSuspend || event.index == kPIEGfxEventGPUResume)) {
                gpud_gpu_suspend_notify(event.index == kPIEGfxEventGPUSuspend ? GPUD_GPU_SUSPEND_NOTICE :
                    GPUD_GPU_RESUME_NOTICE, event.count, event.reserved & (GPUD_GPU_RESUME_RESET | GPUD_GPU_RESUME_LOST));
                continue;
            }
            if (!error && size == sizeof(event) && !receiver->role && event.index == kPIEGfxEventDisplayResume) {
                gpud_display_resume_notify(event.count);
                continue;
            }
            if (error || size != sizeof(event) || event.index >= interrupt_count || !interrupts[event.index].info.size) {
                fprintf(stderr, "pie-gpud: IRQ dequeue result=%#x bytes=%u expected=%zu index=%u count=%u\n",
                    error, size, sizeof(event), event.index, interrupt_count);
                __atomic_add_fetch(&irq_errors, 1, __ATOMIC_RELAXED);
                goto done;
            }
            uint64_t dequeued = mach_absolute_time();
            pthread_mutex_lock(&irq_lock);
            struct interrupt *line = &interrupts[event.index];
            void (*fn)(void *) = interrupt_deliverable(line, event.timestamp) ? line->handler : NULL;
            void *argument = line->argument;
            const void *owner = line->owner;
            line->observed = event.count;
            line->running++;
            pthread_mutex_unlock(&irq_lock);
            struct slow_interrupt slow = { .index = event.index, .busy_index = -1, .count = event.count,
                .event_ns = interrupt_ns(event.timestamp), .dequeue = interrupt_ns(dequeued - event.timestamp) };
            if (slow.dequeue >= GPUD_IRQ_LATENCY_REFERENCE_NS)
                interrupt_busy_find(receiver,event.timestamp,&slow);
            if (fn) {
                uint64_t start = mach_absolute_time();
                uint64_t elapsed = interrupt_ns(start - event.timestamp);
                gpud_io_timing_reset();
                const void *prior = gpud_thread_owner_set(owner);
                fn(argument);
                gpud_thread_owner_set(prior);
                uint64_t handler = interrupt_ns(mach_absolute_time() - start);
                gpud_io_timing_get(&slow.io);
                slow.latency = elapsed;
                slow.handler = handler;
                slow.dequeue = interrupt_ns(dequeued - event.timestamp);
                slow.lock = interrupt_ns(start - dequeued);
                pthread_mutex_lock(&irq_lock);
                if (!line->samples || elapsed < line->minimum) line->minimum = elapsed;
                if (elapsed > line->maximum) line->maximum = elapsed;
                line->samples++;
                line->sum += elapsed;
                if (elapsed >= GPUD_IRQ_LATENCY_REFERENCE_NS) line->at_least_1ms++;
                uint64_t dequeue = interrupt_ns(dequeued - event.timestamp);
                uint64_t lock = interrupt_ns(start - dequeued);
                if (dequeue > line->dequeue_max) line->dequeue_max = dequeue;
                if (lock > line->lock_max) line->lock_max = lock;
                if (handler > line->handler_max) line->handler_max = handler;
                pthread_mutex_unlock(&irq_lock);
            }
            uint64_t ack_start = mach_absolute_time();
            pthread_mutex_lock(&line->control_lock);
            interrupt_method(kPIEGfxAckInterrupt, event.index);
            pthread_mutex_unlock(&line->control_lock);
            uint64_t ack_done = mach_absolute_time();
            uint64_t ack = interrupt_ns(ack_done - ack_start);
            slow.ack = ack;
            slow.masked = interrupt_ns(ack_done - event.timestamp);
            pthread_mutex_lock(&irq_lock);
            if (ack > line->ack_max) line->ack_max = ack;
            if (slow.masked > line->masked_max) line->masked_max = slow.masked;
            if (slow.io.metadata_ns > line->metadata_max) line->metadata_max = slow.io.metadata_ns;
            if (slow.io.scanout_ns > line->scanout_max) line->scanout_max = slow.io.scanout_ns;
            if (slow.io.read_rpc_ns > line->read_rpc_max) line->read_rpc_max = slow.io.read_rpc_ns;
            if (slow.io.write_rpc_ns > line->write_rpc_max) line->write_rpc_max = slow.io.write_rpc_ns;
            uint64_t cost = slow.latency;
            if (slow.handler > cost) cost = slow.handler;
            if (slow.ack > cost) cost = slow.ack;
            if (slow.masked > cost) cost = slow.masked;
            if (cost > line->worst_cost) {
                line->worst_cost = cost;
                line->worst = slow;
            }
            if (cost >= GPUD_IRQ_LATENCY_REFERENCE_NS) {
                if (slow_count < SLOW_INTERRUPT_LIMIT) slow_interrupts[slow_count] = slow;
                slow_count++;
            }
            if (receiver->stats) {
                line->period_events++; line->period_ack += ack;
                if (fn) line->period_handler += slow.handler;
                else line->period_undelivered++;
                receiver->period_events++;
            }
            line->running--;
            pthread_cond_broadcast(&irq_changed);
            pthread_mutex_unlock(&irq_lock);
            receiver->busy[receiver->busy_next]=(struct irq_busy){.begin=busy_begin,
                .end=mach_absolute_time(),.count=event.count,.index=event.index};
            receiver->busy_next=(receiver->busy_next+1)%IRQ_BUSY_LIMIT;
            if (receiver->busy_count<IRQ_BUSY_LIMIT) receiver->busy_count++;
        }
        if (queue_available(queue)) continue;
        struct { mach_msg_header_t header; mach_msg_max_trailer_t trailer; } message;
        kern_return_t error = mach_msg(&message.header, MACH_RCV_MSG, 0,
            sizeof(message), notification, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
        if (error == KERN_SUCCESS) {
            notifications++;
            if (receiver->stats) __atomic_add_fetch(&receiver->period_wakes, 1, __ATOMIC_RELAXED);
            if (!queue_available(queue)) empty_wakes++;
        } else if (error != MACH_RCV_INTERRUPTED) {
            fprintf(stderr, "pie-gpud: interrupt notification result=%#x expected=0|%#x\n", error, MACH_RCV_INTERRUPTED);
            __atomic_add_fetch(&irq_errors, 1, __ATOMIC_RELAXED);
            break;
        }
    }
done:
    if (receiver->role) gpud_gpu_suspend_abandon();
    pthread_mutex_lock(&irq_lock);
    receiver->finished=1;
    pthread_cond_broadcast(&irq_changed);
    pthread_mutex_unlock(&irq_lock);
}
int gpud_irq_start_role(unsigned int role)
{
    if (!started || role>=2) return 0;
    struct irq_receiver *receiver=&receivers[role];
    if (receiver->client) return 0;
    receiver->client=role?gpud_connection():gpud_display_connection();
    if (!receiver->client) return 0;
    const PIEGfxInfo *device=gpud_role_info(role?kPIEGfxGPUClient:kPIEGfxDisplayClient);
    for (unsigned int i=0;i<device->interruptCount;i++) {
        PIEGfxInterrupt info={0}; size_t size=sizeof(info); uint64_t ordinal=i;
        if (IOConnectCallMethod(receiver->client,kPIEGfxGetInterrupt,&ordinal,1,NULL,0,NULL,NULL,&info,&size) ||
            size!=sizeof(info) || info.version!=kPIEGfxABIVersion || info.size!=size || info.index>=interrupt_count ||
            !memchr(info.nodePath,0,sizeof(info.nodePath))) goto fail;
        pthread_mutex_lock(&irq_lock);
        if (interrupts[info.index].info.size) { pthread_mutex_unlock(&irq_lock); goto fail; }
        interrupts[info.index].info=info;
        if (role) interrupts[info.index].gpu=1;
        pthread_mutex_unlock(&irq_lock);
    }
    receiver->notification=IODataQueueAllocateNotificationPort();
    if (!receiver->notification) goto fail;
    mach_vm_size_t size=0;
    if (IOConnectMapMemory64(receiver->client,kPIEGfxEventQueue,mach_task_self(),&receiver->address,&size,kIOMapAnywhere) ||
        size<sizeof(IODataQueueMemory)) goto fail;
    receiver->queue=(IODataQueueMemory *)receiver->address;
    if (receiver->queue->queueSize>size-sizeof(IODataQueueMemory) ||
        IOConnectSetNotificationPort(receiver->client,kPIEGfxEventQueue,receiver->notification,0)) goto fail;
    receiver->role=role;
    const void *prior=gpud_thread_owner_set(NULL);
    int started_thread=gpud_platform_thread_start(interrupt_thread,receiver,0);
    gpud_thread_owner_set(prior);
    if (started_thread) goto fail;
    receiver->started=1; return 0;
fail:
    gpud_irq_stop_role(role); return -EIO;
}
int gpud_irq_start(void)
{
    if (started || (!gpud_connection() && !gpud_display_connection())) return 0;
    if (mach_timebase_info(&interrupt_timebase) || !interrupt_timebase.denom) return -1;
    slow_count=notifications=empty_wakes=0;
    interrupt_count=128; interrupts=calloc(interrupt_count,sizeof(*interrupts));
    if (!interrupts) return -1;
    for (control_count=0;control_count<interrupt_count;control_count++)
        if (pthread_mutex_init(&interrupts[control_count].control_lock,NULL)) goto fail;
    started=1;
    for (unsigned int role=0;role<2;role++) if (gpud_irq_start_role(role)) goto fail;
    return 0;
fail:
    started=1; gpud_irq_stop(); return -1;
}
unsigned int gpud_interrupt_errors(void) { return __atomic_load_n(&irq_errors, __ATOMIC_RELAXED); }
void gpud_interrupt_latency(struct gpud_latency *latency)
{
    *latency = (struct gpud_latency){0};
    pthread_mutex_lock(&irq_lock);
    for (unsigned int i = 0; i < interrupt_count; i++) {
        struct interrupt *line = &interrupts[i];
        if (line->masked_max > latency->masked_maximum) latency->masked_maximum = line->masked_max;
        if (!line->samples) continue;
        if (!latency->samples || line->minimum < latency->minimum) latency->minimum = line->minimum;
        if (line->maximum > latency->maximum) latency->maximum = line->maximum;
        latency->samples += line->samples;
        latency->total += line->sum;
        latency->at_least_1ms += line->at_least_1ms;
    }
    pthread_mutex_unlock(&irq_lock);
}
static void print_slow_interrupt(const char *kind, const struct slow_interrupt *event)
{
    fprintf(stderr, "pie-gpud: %s IRQ index=%u count=%llu event_ns=%llu latency_ns=%llu dequeue_ns=%llu lock_ns=%llu handler_ns=%llu ack_ns=%llu masked_ns=%llu busy_index=%d busy_count=%llu busy_begin_ns=%llu busy_end_ns=%llu mmio_metadata_ns=%llu scanout_wait_ns=%llu read_rpc_ns=%llu write_rpc_ns=%llu target<%llu provisional=1 reference<%llu\n",
        kind, event->index, event->count, event->event_ns, event->latency, event->dequeue,
        event->lock, event->handler, event->ack, event->masked, event->busy_index, event->busy_count,
        event->busy_begin_ns, event->busy_end_ns, event->io.metadata_ns, event->io.scanout_ns,
        event->io.read_rpc_ns, event->io.write_rpc_ns, GPUD_IRQ_LATENCY_LIMIT_NS, GPUD_IRQ_LATENCY_REFERENCE_NS);
}
void gpud_interrupt_stats(void)
{
    pthread_mutex_lock(&irq_lock);
    fprintf(stderr, "pie-gpud: IRQ notifications=%llu empty_wakes=%llu receive_timeouts=0\n", notifications, empty_wakes);
    for (unsigned int i = 0; i < interrupt_count; i++) {
        struct interrupt *line = &interrupts[i];
        if (line->stale) fprintf(stderr, "pie-gpud: IRQ index=%u prior_power_events=%llu dispatched=0\n", i, line->stale);
        if (line->samples)
            fprintf(stderr, "pie-gpud: IRQ index=%u path=%s handlers=%llu observed=%llu latency_ns min=%llu mean=%llu max=%llu target<%llu provisional=1 reference<%llu at_least_1ms=%llu dequeue_max_ns=%llu lock_max_ns=%llu handler_max_ns=%llu ack_max_ns=%llu masked_max_ns=%llu mmio_metadata_max_ns=%llu scanout_wait_max_ns=%llu read_rpc_max_ns=%llu write_rpc_max_ns=%llu\n",
                i, line->info.nodePath, line->samples, line->observed, line->minimum,
                line->sum / line->samples, line->maximum, GPUD_IRQ_LATENCY_LIMIT_NS, GPUD_IRQ_LATENCY_REFERENCE_NS,
                line->at_least_1ms, line->dequeue_max, line->lock_max,
                line->handler_max, line->ack_max, line->masked_max, line->metadata_max, line->scanout_max,
                line->read_rpc_max, line->write_rpc_max);
        if (line->worst_cost >= GPUD_IRQ_LATENCY_REFERENCE_NS) print_slow_interrupt("worst", &line->worst);
    }
    for (uint64_t i = 0; i < slow_count && i < SLOW_INTERRUPT_LIMIT; i++)
        print_slow_interrupt("slow", &slow_interrupts[i]);
    fprintf(stderr, "pie-gpud: slow IRQ records=%llu capacity=%u protected_by_irq_lock=1\n", slow_count, SLOW_INTERRUPT_LIMIT);
    pthread_mutex_unlock(&irq_lock);
}
void gpud_irq_stop_role(unsigned int role)
{
    if (!started || role>=2) return;
    struct irq_receiver *receiver=&receivers[role];
    for (unsigned int i=0;i<interrupt_count;i++)
        if (interrupts[i].handler && interrupts[i].gpu==(int)role) gpud_platform_irq_disable(&interrupts[i]);
    pthread_mutex_lock(&irq_lock);
    receiver->stopping=1; wake_interrupt_receiver(receiver);
    while (receiver->started && !receiver->finished) pthread_cond_wait(&irq_changed,&irq_lock);
    pthread_mutex_unlock(&irq_lock);
    if (receiver->client && IOConnectSetNotificationPort(receiver->client,kPIEGfxEventQueue,MACH_PORT_NULL,0)) irq_errors++;
    if (receiver->address && IOConnectUnmapMemory64(receiver->client,kPIEGfxEventQueue,mach_task_self(),receiver->address)) irq_errors++;
    if (receiver->notification) mach_port_mod_refs(mach_task_self(),receiver->notification,MACH_PORT_RIGHT_RECEIVE,-1);
    pthread_mutex_lock(&irq_lock);
    *receiver=(struct irq_receiver){0};
    for (unsigned int i=0;i<interrupt_count;i++) if (interrupts[i].info.size && interrupts[i].gpu==(int)role) {
        interrupts[i].info=(PIEGfxInterrupt){0};
        interrupts[i].handler=NULL; interrupts[i].argument=NULL;
        interrupts[i].running=0; interrupts[i].enabled=interrupts[i].power_saved=0;
    }
    pthread_mutex_unlock(&irq_lock);
}
void gpud_irq_stop(void)
{
    if (!started) return;
    gpud_interrupt_stats();
    for (unsigned int role=0;role<2;role++) gpud_irq_stop_role(role);
    for (unsigned int i=0;i<control_count;i++) pthread_mutex_destroy(&interrupts[i].control_lock);
    pthread_mutex_lock(&irq_lock);
    control_count=0; free(interrupts); interrupts=NULL; interrupt_count=0; started=0;
    pthread_mutex_unlock(&irq_lock);
}
static int firmware_clock_write(unsigned int selector,unsigned int clock,uint64_t value,unsigned int *state);

struct notification_test {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    IODataQueueMemory *memory;
    unsigned int consumed, sent;
    int stopped, error;
};
static void *notification_producer(void *argument)
{
    struct notification_test *test = argument;
    for (unsigned int batch = 0; batch < 256; batch++) {
        pthread_mutex_lock(&test->lock);
        while (!test->stopped && test->consumed != batch * 4)
            pthread_cond_wait(&test->changed, &test->lock);
        int stop = test->stopped;
        pthread_mutex_unlock(&test->lock);
        if (stop) break;
        for (uint32_t index = batch * 4; index < (batch + 1) * 4; index++) {
            kern_return_t error = IODataQueueEnqueue(test->memory, &index, sizeof(index));
            pthread_mutex_lock(&test->lock);
            if (error && error != MACH_SEND_TIMED_OUT) test->error = error;
            test->sent++;
            stop = test->error != 0;
            pthread_mutex_unlock(&test->lock);
            if (stop) return NULL;
        }
    }
    return NULL;
}
static int queue_notifications(unsigned int *received)
{
    struct notification_test test = { .lock = PTHREAD_MUTEX_INITIALIZER,
        .changed = PTHREAD_COND_INITIALIZER };
    *received = 0;
    test.memory = calloc(1, DATA_QUEUE_MEMORY_HEADER_SIZE + 256 + DATA_QUEUE_MEMORY_APPENDIX_SIZE);
    mach_port_t port = IODataQueueAllocateNotificationPort();
    int error = !test.memory || !port;
    int thread_started = 0, have_send_right = 0;
    pthread_t producer;
    unsigned int timeouts = 0;
    if (error) goto finish;
    test.memory->queueSize = 256;
    error = mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND);
    if (error) goto finish;
    have_send_right = 1;
    error = IODataQueueSetNotificationPort(test.memory, port);
    if (error) goto finish;
    error = pthread_create(&producer, NULL, notification_producer, &test);
    if (error) goto finish;
    thread_started = 1;
    while (*received < 1024 && !error) {
        while (queue_available(test.memory)) {
            uint32_t index = UINT32_MAX, size = sizeof(index);
            error = IODataQueueDequeue(test.memory, &index, &size);
            if (error || size != sizeof(index) || index != *received) {
                fprintf(stderr, "pie-gpud: queue test dequeue result=%#x expected=0 bytes=%u expected=%zu sequence=%u expected=%u\n",
                    error, size, sizeof(index), index, *received);
                error = -1;
                break;
            }
            (*received)++;
            pthread_mutex_lock(&test.lock);
            test.consumed = *received;
            pthread_cond_broadcast(&test.changed);
            pthread_mutex_unlock(&test.lock);
        }
        if (error || *received == 1024) break;
        sched_yield();
        if (queue_available(test.memory)) continue;
        struct { mach_msg_header_t header; mach_msg_max_trailer_t trailer; } message;
        error = mach_msg(&message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
            sizeof(message), port, 1000, MACH_PORT_NULL);
        if (error == MACH_RCV_TIMED_OUT) timeouts++;
    }
finish:
    if (thread_started) {
        pthread_mutex_lock(&test.lock);
        test.stopped = 1;
        pthread_cond_broadcast(&test.changed);
        pthread_mutex_unlock(&test.lock);
        int joined = pthread_join(producer, NULL);
        if (joined) { fprintf(stderr, "pie-gpud: queue test join result=%d expected=0\n", joined); error = joined; }
    }
    if (have_send_right) {
        kern_return_t result = mach_port_deallocate(mach_task_self(), port);
        if (result) { fprintf(stderr, "pie-gpud: queue test drop send right result=%#x expected=0\n", result); error = result; }
    }
    if (port) {
        kern_return_t result = mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1);
        if (result) { fprintf(stderr, "pie-gpud: queue test drop receive right result=%#x expected=0\n", result); error = result; }
    }
    free(test.memory);
    pthread_cond_destroy(&test.changed);
    pthread_mutex_destroy(&test.lock);
    fprintf(stderr, "pie-gpud: queue test received=%u expected=1024 sent=%u expected=1024 timeouts=%u expected=0 producer_result=%#x expected=0 receive_result=%#x expected=0\n",
        *received, test.sent, timeouts, test.error, error);
    return error || test.error || timeouts || *received != 1024 || test.sent != 1024;
}
int gpud_selftest_queue(void)
{
    unsigned int received = 0;
    int failed = queue_notifications(&received);
    fprintf(stderr, "pie-gpud: selftest-queue: %s\n", failed ? "FAIL" : "PASS");
    return failed != 0;
}

unsigned long long gpud_gpu_reset_count(void)
{
    return __atomic_load_n(&gpu_resets, __ATOMIC_RELAXED);
}
unsigned long long gpud_gpu_resume_reset_count(void)
{
    return __atomic_load_n(&gpu_resume_resets, __ATOMIC_RELAXED);
}
void gpud_gpu_resume_scope(unsigned int active)
{
    gpu_resume_scope = active;
}
static int gpu_interrupts_suspend(void)
{
    if (!started) return 0;
    int status = 0;
    for (unsigned int i = 0; i < interrupt_count; i++) {
        struct interrupt *line = &interrupts[i];
        if (!line->gpu) continue;
        pthread_mutex_lock(&irq_lock);
        line->power_saved = line->handler && (line->enabled || line->power_saved);
        pthread_mutex_unlock(&irq_lock);
        if (interrupt_disable(line)) status = -EIO;
    }
    struct timespec deadline;
    int timed = clock_gettime(CLOCK_REALTIME, &deadline);
    if (timed) {
        fprintf(stderr, "pie-gpud: V3D interrupt drain clock result=%d expected=0 errno=%d\n", timed, errno);
        return -EIO;
    }
    deadline.tv_sec += 2;
    pthread_mutex_lock(&irq_lock);
    int error = 0;
    unsigned int active;
    do {
        active = 0;
        for (unsigned int i = 0; i < interrupt_count; i++)
            if (interrupts[i].gpu) active += interrupts[i].running;
        if (!active || error) break;
        error = pthread_cond_timedwait(&irq_changed, &irq_lock, &deadline);
    } while (1);
    uint64_t cutoff = mach_absolute_time();
    for (unsigned int i = 0; i < interrupt_count; i++)
        if (interrupts[i].gpu) interrupts[i].accept_after = cutoff;
    pthread_mutex_unlock(&irq_lock);
    if (active || error || status) {
        fprintf(stderr, "pie-gpud: V3D interrupt drain active=%u expected=0 wait_result=%d expected=0 disable_status=%d expected=0\n",
            active, error, status);
        status = -EIO;
    }
    return status;
}
static int gpu_interrupts_resume(int resume)
{
    int status = 0;
    for (unsigned int i = 0; i < interrupt_count; i++) {
        struct interrupt *line = &interrupts[i];
        if (!line->gpu) continue;
        pthread_mutex_lock(&irq_lock);
        int enable = line->power_taken = resume && line->power_saved && line->handler;
        if (resume || !line->handler) line->power_saved = 0;
        pthread_mutex_unlock(&irq_lock);
        if (enable && interrupt_enable(line)) status = -EIO;
    }
    if (status) for (unsigned int i=0;i<interrupt_count;i++)
        if (interrupts[i].gpu) interrupt_disable(&interrupts[i]);
    return status;
}
static void gpu_interrupts_again(void)
{
    pthread_mutex_lock(&irq_lock);
    for (unsigned int i=0;i<interrupt_count;i++)
        if (interrupts[i].gpu && interrupts[i].power_taken && interrupts[i].handler) interrupts[i].power_saved=1;
    pthread_mutex_unlock(&irq_lock);
}
static int firmware_clock_write(unsigned int selector,unsigned int clock,uint64_t value,unsigned int *state)
{
    if (clock>=kPIEGfxClockCount ||
        (selector!=kPIEGfxClockSet && selector!=kPIEGfxClockSetState) ||
        (selector==kPIEGfxClockSet && !value) || (selector==kPIEGfxClockSetState && value>1)) return -EINVAL;
    int gpu=clock==kPIEGfxClockGPU;
    if (gpu) {
        int failed=gpud_gpu_device_error();
        if (failed) return failed;
        pthread_mutex_lock(&power_lock);
        failed=gpud_gpu_device_error();
        if (failed) { pthread_mutex_unlock(&power_lock); return failed; }
    }
    int status=gpu?gpu_interrupts_suspend():0;
    int rate_rejected=0;
    if (!status && gpu) status=gpud_gpu_mappings(0);
    uint64_t input[2]={clock,value},verified=kPIEGfxUnknown;
    uint32_t count=1;
    io_connect_t client=gpu?gpud_connection():gpud_display_connection();
    if (!status) {
        kern_return_t result=selector==kPIEGfxClockSetState?
            IOConnectCallScalarMethod(client,selector,input,2,&verified,&count):
            IOConnectCallMethod(client,selector,input,2,NULL,0,NULL,NULL,NULL,NULL);
        if (result || (selector==kPIEGfxClockSetState && (count!=1 || verified!=value))) {
            status=-EIO;
            rate_rejected=selector==kPIEGfxClockSet && result;
        }
    }
    if (gpu) {
        int on=selector==kPIEGfxClockSet || value==kPIEGfxOn;
        if ((!status || rate_rejected) && on) {
            int mapped=gpud_gpu_mappings(1);
            if (mapped && rate_rejected) { gpud_platform_io_fail(mapped); rate_rejected=0; }
            if (!status) status=mapped;
        }
        int restored=gpu_interrupts_resume((!status || rate_rejected) && on);
        if (restored && rate_rejected) gpud_platform_io_fail(restored);
        if (!status) status=restored;
        pthread_mutex_unlock(&power_lock);
    }
    if (!status && state) *state=(unsigned int)verified;
    return status;
}
static int gpu_power_status(kern_return_t error)
{
    return error==kIOReturnBusy?-EBUSY:error==kIOReturnTimeout?-ETIMEDOUT:-EIO;
}
static int gpu_power_failure(unsigned int operation,int error)
{
    if (operation<3 && error) {
        error=gpud_gpu_device_error()?:error;
        gpud_gpu_state_set(GPUD_GPU_FAILED,error);
        gpud_gpu_retirement_fail(error);
        gpud_platform_io_fail(error);
    }
    return error;
}
static int v3d_hold(unsigned int resume,unsigned int *state,int retire)
{
    if (state) *state=kPIEGfxUnknown;
    if (resume>1) {
        fprintf(stderr,"pie-gpud: V3D hold resume=%u expected=0..1\n",resume);
        return -EINVAL;
    }
    if (gpud_device_error(GPUD_DEVICE_GPU)) return -EIO;
    int failed=gpud_gpu_device_error();
    if (failed) return failed;
    pthread_mutex_lock(&power_lock);
    failed=gpud_gpu_device_error();
    if (failed) { pthread_mutex_unlock(&power_lock); return failed; }
    gpud_phase("gpu.power.hold.begin",resume,0);
    gpud_gpu_power_begin(0);
    int status=gpu_interrupts_suspend();
    uint64_t power=kPIEGfxUnknown;
    uint32_t count=1;
    gpud_phase("rpc.power.query.begin",3,0);
    kern_return_t queried=IOConnectCallScalarMethod(gpud_connection(),kPIEGfxGPUPowerState,(uint64_t[]){kPIEGfxTargetV3D},1,&power,&count);
    gpud_phase("rpc.power.query.end",power,queried);
    if (state) *state=(unsigned int)power;
    if (queried || count!=1 || power!=kPIEGfxOn) status=-EIO;
    if (gpu_interrupts_resume(!status && resume)) status=-EIO;
    status=gpu_power_failure(0,status);
    gpud_phase("gpu.power.hold.end",resume,status);
    if (status) fprintf(stderr,"pie-gpud: V3D hold resume=%u power_rpc=not-requested state=%llu expected=%u query=%#x expected=0 count=%u expected=1 status=%d expected=0\n",
        resume,power,kPIEGfxOn,queried,count,status);
    gpud_v3d_power_result(4,(int)resume,status,(unsigned int)power);
    if (!status && retire) status=gpud_gpu_retire_powered((unsigned int)power);
    pthread_mutex_unlock(&power_lock);
    return status;
}
static void gpu_count_reset(unsigned int operation,int status)
{
    if (operation>2) return;
    int reset=!status && operation==2,counted=reset && gpu_power_last!=0;
    gpu_power_last=status?3:operation;
    if (reset && gpu_resume_scope) __atomic_add_fetch(&gpu_resume_resets,1,__ATOMIC_RELAXED);
    else if (counted) __atomic_add_fetch(&gpu_resets,1,__ATOMIC_RELAXED);
}
int gpud_platform_v3d_power(unsigned int operation, unsigned int *state)
{
    if (state) *state = kPIEGfxUnknown;
    if (operation > 3) {
        fprintf(stderr,"pie-gpud: V3D power operation=%u expected=0..3\n",operation);
        return -EINVAL;
    }
    if (gpud_device_error(GPUD_DEVICE_GPU)) return -EIO;
    int failed=gpud_gpu_device_error();
    if (operation<3 && failed) return failed;
    pthread_mutex_lock(&power_lock);
    failed=gpud_gpu_device_error();
    if (operation<3 && failed) { pthread_mutex_unlock(&power_lock); return failed; }
    gpud_phase("gpu.power.barrier.begin",operation,0);
    gpud_gpu_power_begin(operation);
    int suspended = operation == 3 ? 0 : gpu_interrupts_suspend();
    gpud_phase("gpu.power.barrier.end",operation,suspended);
    int status = suspended;
    int transition = !status && (operation == 0 || operation == 2);
    if (transition) gpud_gpu_registers_transition(1);
    if (!status && operation<3) status=gpud_gpu_mappings(0);
    kern_return_t error = 0;
    int called = 0;
    if (!status && operation < 3) {
        called = 1;
        gpud_phase("rpc.power.begin",operation,0);
        fprintf(stderr,"pie-gpud: V3D power begin operation=%u\n",operation);
        error = IOConnectCallScalarMethod(gpud_connection(), kPIEGfxGPUPower, (uint64_t[]){kPIEGfxTargetV3D,operation}, 2, NULL, NULL);
        gpud_phase("rpc.power.end",operation,error);
    }
    uint64_t power = kPIEGfxUnknown;
    uint32_t count = 1;
    gpud_phase("rpc.power.query.begin",operation,0);
    kern_return_t queried = IOConnectCallScalarMethod(gpud_connection(), kPIEGfxGPUPowerState, (uint64_t[]){kPIEGfxTargetV3D}, 1, &power, &count);
    gpud_phase("rpc.power.query.end",power,queried);
    if (state) *state = (unsigned int)power;
    if (!status && error) status=gpu_power_status(error);
    if (!status && (queried || count != 1 || power > kPIEGfxUnknown ||
        (operation != 1 && operation != 3 && power != kPIEGfxOn) ||
        (operation == 1 && power != kPIEGfxOff))) status=queried?gpu_power_status(queried):-EIO;
    if (operation < 3) {
        if (!called) status = -EIO;
        if (!status && operation!=1) status=gpud_gpu_mappings(1);
        if (gpu_interrupts_resume(!status && operation != 1 && power == kPIEGfxOn)) status = -EIO;
    }
    status=gpud_gpu_power_end(operation,status);
    status=gpu_power_failure(operation,status);
    gpu_count_reset(operation,status);
    gpud_phase("gpu.power.verify.end",power,status);
    if (operation < 3 && !called)
        fprintf(stderr, "pie-gpud: V3D power operation=%u rpc=skipped barrier_status=%d expected=0 state=%llu expected_state=%u query=%#x expected=0 count=%u expected=1 status=%d expected=0\n",
            operation, suspended, power, operation == 1 ? kPIEGfxOff : kPIEGfxOn, queried, count, status);
    else if (operation < 3)
        fprintf(stderr, "pie-gpud: V3D power operation=%u rpc=called result=%#x expected=0 state=%llu expected_state=%u query=%#x expected=0 count=%u expected=1 status=%d expected=0\n",
            operation, error, power, operation == 1 ? kPIEGfxOff : kPIEGfxOn, queried, count, status);
    else if (status)
        fprintf(stderr, "pie-gpud: V3D power query result=%#x expected=0 state=%llu expected=0..2 count=%u expected=1 status=%d expected=0\n",
            queried, power, count, status);
    gpud_v3d_power_result(operation,called,status,(unsigned int)power);
    if (transition) gpud_gpu_registers_transition(0);
    pthread_mutex_unlock(&power_lock);
    return status;
}
int gpud_platform_mali_suspend(void)
{
    if (gpud_device_error(GPUD_DEVICE_GPU)) return -EIO;
    pthread_mutex_lock(&power_lock);
    int status=gpud_gpu_device_error();
    if (!status) status=gpu_interrupts_suspend();
    if (!status) status=gpud_gpu_mappings(0);
    pthread_mutex_unlock(&power_lock);
    fprintf(stderr,"pie-gpud: Mali suspend interrupts and mappings status=%d\n",status);
    return status;
}
int gpud_gpu_suspend_ack(unsigned long long sequence,int refused)
{
    uint64_t input[2]={sequence,refused?1:0};
    kern_return_t error=IOConnectCallScalarMethod(gpud_connection(),kPIEGfxGPUSuspendAck,input,2,NULL,NULL);
    if (error==kIOReturnAborted) {
        fprintf(stderr,"pie-gpud: GPU suspend answer sequence=%llu came after the kernel refused the suspend\n",sequence);
        return -ETIMEDOUT;
    }
    if (error) fprintf(stderr,"pie-gpud: GPU suspend answer sequence=%llu refused=%d result=%#x expected=0\n",
        sequence,refused,error);
    return error?-EIO:0;
}
static int power_cancelled(unsigned int operation)
{
    return operation==GPUD_POWER_ON && (gpud_should_stop() || gpud_gpu_service_stopping());
}
enum { ADRENO_UNPROVED, ADRENO_OFF, ADRENO_KEPT_OFF };
static int adreno_power_undo(unsigned int *state,int status)
{
    uint64_t power=kPIEGfxUnknown;
    uint32_t count=1;
    int drained=gpu_interrupts_suspend();
    gpud_gpu_mappings(0);
    kern_return_t error=IOConnectCallScalarMethod(gpud_connection(),kPIEGfxGPUPower,(uint64_t[]){kPIEGfxTargetAdreno,GPUD_POWER_OFF},2,NULL,NULL);
    kern_return_t queried=IOConnectCallScalarMethod(gpud_connection(),kPIEGfxGPUPowerState,(uint64_t[]){kPIEGfxTargetAdreno},1,&power,&count);
    if (queried || count!=1) power=kPIEGfxUnknown;
    if (state) *state=(unsigned int)power;
    if (power==kPIEGfxOff) gpud_shutdown_adreno(0);
    fprintf(stderr,"pie-gpud: Adreno power on failed status=%d; interrupts=%d power off result=%#x query=%#x state=%llu\n",
        status,drained,error,queried,(unsigned long long)power);
    if (drained || power!=kPIEGfxOff || (error && error!=kIOReturnNotPermitted)) return ADRENO_UNPROVED;
    return error?ADRENO_KEPT_OFF:ADRENO_OFF;
}
static int adreno_given_back;
static int tables_power(unsigned int target,const char *name,unsigned int operation,unsigned int *state)
{
    if (state) *state=kPIEGfxUnknown;
    if (operation>3) return -EINVAL;
    int release=operation==1;
    if (!gpud_target_available(target)) {
        if (target!=kPIEGfxTargetAdreno || !release || !__atomic_load_n(&adreno_given_back,__ATOMIC_ACQUIRE)) return -ENODEV;
        if (state) *state=kPIEGfxOff;
        return 0;
    }
    if (gpud_device_error(GPUD_DEVICE_GPU) && !release) return -EIO;
    int failed=gpud_device_error(GPUD_DEVICE_GPU)?-EIO:gpud_gpu_device_error();
    if (operation<3 && failed && !release) return failed;
    pthread_mutex_lock(&power_lock);
    failed=gpud_device_error(GPUD_DEVICE_GPU)?-EIO:gpud_gpu_device_error();
    if (operation<3 && failed && !release) { pthread_mutex_unlock(&power_lock); return failed; }
    if (power_cancelled(operation)) { pthread_mutex_unlock(&power_lock); return -ECANCELED; }
    gpud_gpu_power_begin(operation);
    int status=operation==3?0:gpu_interrupts_suspend();
    int transition=!status && (operation==0 || operation==2);
    if (transition) gpud_gpu_registers_transition(1);
    kern_return_t error=0;
    if (!status && operation<3) {
        status=gpud_gpu_mappings(0);
        if (!status && target==kPIEGfxTargetAdreno && operation==GPUD_POWER_ON) gpud_shutdown_adreno(1);
        if (!status) error=IOConnectCallScalarMethod(gpud_connection(),kPIEGfxGPUPower,(uint64_t[]){target,operation},2,NULL,NULL);
        unsigned long long until=gpud_platform_uptime_ns()+GPUD_MALI_SUSPEND_WAIT_NS;
        unsigned int retries=0;
        while (!status && error==kIOReturnBusy && gpud_platform_uptime_ns()<until) {
            if (power_cancelled(operation)) break;
            gpud_sleep_us(10000);
            if (power_cancelled(operation)) break;
            retries++;
            error=IOConnectCallScalarMethod(gpud_connection(),kPIEGfxGPUPower,(uint64_t[]){target,operation},2,NULL,NULL);
        }
        if (retries) fprintf(stderr,"pie-gpud: %s power operation=%u busy retries=%u result=%#x\n",name,operation,retries,error);
    }
    uint64_t power=kPIEGfxUnknown;
    uint32_t count=1;
    kern_return_t queried=IOConnectCallScalarMethod(gpud_connection(),kPIEGfxGPUPowerState,(uint64_t[]){target},1,&power,&count);
    if (state) *state=(unsigned int)power;
    if (target==kPIEGfxTargetAdreno && !queried && count==1 && power==kPIEGfxOff) gpud_shutdown_adreno(0);
    int kept_off=target==kPIEGfxTargetAdreno && operation<3 && error==kIOReturnNotPermitted;
    int proved=kept_off && !queried && count==1 && power==kPIEGfxOff;
    if (!status && error && !(release && proved)) status=gpu_power_status(error);
    if (!status && (queried || count!=1 || power>kPIEGfxUnknown ||
        (operation<3 && power!=(operation==1?kPIEGfxOff:kPIEGfxOn)))) status=queried?gpu_power_status(queried):-EIO;
    if (operation==3 && !status && power==kPIEGfxUnknown) status=-ENODEV;
    if (!status && (operation==0 || operation==2)) status=gpud_gpu_mappings(1);
    if (!status && operation==1) gpud_gpu_mmu_disabled();
    if (!status && (operation==0 || operation==2)) gpud_gpu_mmu_active();
    status=gpud_gpu_power_end(operation,status);
    if (operation<3 && gpu_interrupts_resume(!status && operation!=1)) {
        status=-EIO;
        if (target==kPIEGfxTargetAdreno) gpu_interrupts_again();
    }
    int undone=0;
    if (target==kPIEGfxTargetAdreno && operation==GPUD_POWER_ON && status && !kept_off) {
        if (queried || count!=1 || power!=kPIEGfxOff) {
            int undo=adreno_power_undo(state,status);
            kept_off=proved=undo==ADRENO_KEPT_OFF;
            undone=undo==ADRENO_OFF;
        } else undone=error && error!=kIOReturnBusy;
    }
    if (release && failed) {
        fprintf(stderr,"pie-gpud: %s released after a GPU failure result=%d\n",name,status);
        status=failed;
    }
    int suspend_busy=operation==GPUD_POWER_ON && error==kIOReturnBusy && status==-EBUSY &&
        !queried && count==1 && power==kPIEGfxOff && !gpud_device_error(GPUD_DEVICE_GPU) &&
        !gpud_gpu_device_error() && !gpud_gpu_retirement_error() && !gpud_platform_io_status();
    if (kept_off) {
        gpud_adreno_kept_off();
        if (!release) status=-ENODEV;
    }
    if (proved && !(release && status)) {
        gpud_gpu_mmu_disabled();
        if (!gpud_gpu_power_end(GPUD_POWER_OFF,0)) __atomic_store_n(&adreno_given_back,1,__ATOMIC_RELEASE);
    } else if (undone && !gpud_gpu_retirement_error()) {
        gpud_gpu_mmu_disabled();
        gpud_gpu_power_end(GPUD_POWER_OFF,0);
    } else if (!suspend_busy) {
        if (status==-EBUSY && (error==kIOReturnBusy || queried==kIOReturnBusy)) status=-EIO;
        status=gpu_power_failure(operation,status);
    }
    gpu_count_reset(operation,status);
    if (operation<3 && !kept_off) fprintf(stderr,"pie-gpud: %s power operation=%u result=%#x query=%#x state=%llu count=%u status=%d\n",
        name,operation,error,queried,power,count,status);
    if (transition) gpud_gpu_registers_transition(0);
    pthread_mutex_unlock(&power_lock);
    return status;
}
int gpud_platform_mali_power(unsigned int operation,unsigned int *state)
{ return tables_power(kPIEGfxTargetMali,"Mali",operation,state); }
int gpud_platform_adreno_power(unsigned int operation,unsigned int *state)
{
    if (state) *state=kPIEGfxUnknown;
    if (operation==GPUD_POWER_RESET) return -EOPNOTSUPP;
    return tables_power(kPIEGfxTargetAdreno,"Adreno",operation,state);
}

static int adreno_status(kern_return_t error)
{
    switch (error) {
    case kIOReturnSuccess: return 0;
    case kIOReturnBadArgument: return -EINVAL;
    case kIOReturnNotPermitted: return -EPERM;
    case kIOReturnUnsupported: return -EOPNOTSUPP;
    case kIOReturnNoMemory: return -ENOMEM;
    case kIOReturnTimeout: return -ETIMEDOUT;
    default: return -EIO;
    }
}
static int adreno_ready(void)
{
    if (gpud_gpu_active_target()!=kPIEGfxTargetAdreno) return -ENODEV;
    return gpud_device_error(GPUD_DEVICE_GPU)?-EIO:0;
}
int gpud_platform_gpu_table_set(unsigned int space,uint64_t table)
{
    int status=adreno_ready();
    if (status) return status;
    if (space>=GPUD_GPU_TABLE_COUNT) return -EINVAL;
    kern_return_t error=IOConnectCallScalarMethod(gpud_connection(),kPIEGfxAdrenoTable,(uint64_t[]){space,table},2,NULL,NULL);
    if (error) fprintf(stderr,"pie-gpud: Adreno table space=%u address=%#llx result=%#x expected=0\n",space,(unsigned long long)table,error);
    return adreno_status(error);
}
int gpud_platform_gpu_table_flush(unsigned int space)
{
    int status=adreno_ready();
    if (status) return status;
    if (space>=GPUD_GPU_TABLE_COUNT) return -EINVAL;
    kern_return_t error=IOConnectCallScalarMethod(gpud_connection(),kPIEGfxAdrenoFlush,(uint64_t[]){space},1,NULL,NULL);
    if (error) fprintf(stderr,"pie-gpud: Adreno flush space=%u result=%#x expected=0\n",space,error);
    return adreno_status(error);
}
int gpud_platform_gpu_hardware(struct gpud_gpu_hardware *hardware)
{
    if (!hardware) return -EINVAL;
    memset(hardware,0,sizeof(*hardware));
    int status=adreno_ready();
    if (status) return status;
    PIEGfxAdrenoState state={0}; size_t size=sizeof(state);
    kern_return_t error=IOConnectCallStructMethod(gpud_connection(),kPIEGfxAdrenoGetState,NULL,0,&state,&size);
    if (error) return adreno_status(error);
    if (size!=sizeof(state) || state.version!=kPIEGfxABIVersion || state.size!=size || state.reserved ||
        state.zap>kPIEGfxAdrenoZapFailed) return -EIO;
    *hardware=(struct gpud_gpu_hardware){
        .firmware=state.zap, .firmware_result=state.zapResult, .power_step=state.powerStep,
        .fault_count=state.faultCount, .fault_source=state.faultSource, .fault_status=state.faultStatus,
        .fault_syndrome=state.faultSyndrome, .fault_stream=state.faultStream,
        .fault_address=state.faultAddress, .fault_table=state.faultTable };
    return 0;
}
int gpud_platform_gpu_firmware(const void *image,unsigned long size)
{
    struct gpud_gpu_hardware before;
    int status=gpud_platform_gpu_hardware(&before);
    if (status) return status;
    if (!image || !size || size>GPUD_GPU_FIRMWARE_LIMIT) return -EINVAL;
    if (before.firmware!=GPUD_GPU_FIRMWARE_NONE) return before.firmware==GPUD_GPU_FIRMWARE_ACTIVE?0:-EPERM;
    void *pixels;
    void *buffer=gpud_gpu_alloc(size,gpud_gpu_dma_mask(),GPUD_GPU_ALLOC_CONTIGUOUS|GPUD_GPU_ALLOC_CACHED,NULL,&pixels);
    if (!buffer) return -ENOMEM;
    memcpy(pixels,image,size);
    kern_return_t error=IOConnectCallScalarMethod(gpud_connection(),kPIEGfxAdrenoZap,
        (uint64_t[]){gpud_memory_kernel_handle(buffer),size},2,NULL,NULL);
    gpud_platform_memory_free(buffer);
    struct gpud_gpu_hardware after;
    int queried=gpud_platform_gpu_hardware(&after);
    fprintf(stderr,"pie-gpud: Adreno zap shader result=%#x expected=0 state=%u expected=%u firmware_result=%d query=%d\n",
        error,after.firmware,GPUD_GPU_FIRMWARE_ACTIVE,after.firmware_result,queried);
    status=adreno_status(error);
    if (!status) status=queried;
    return !status && after.firmware!=GPUD_GPU_FIRMWARE_ACTIVE?-EIO:status;
}

static int clock_reply(unsigned int clock,unsigned int selector,PIEGfxClockInfo *info)
{
    io_connect_t client=clock==kPIEGfxClockGPU?gpud_connection():gpud_display_connection();
    uint64_t input=clock;
    size_t size=sizeof(*info);
    memset(info,0,sizeof(*info));
    kern_return_t error=IOConnectCallMethod(client,selector,&input,1,NULL,0,NULL,NULL,info,&size);
    if (selector==kPIEGfxClockRange && clock==kPIEGfxClockGPU && gpud_target(kPIEGfxTargetMali,NULL)) {
        unsigned long long until=gpud_platform_uptime_ns()+GPUD_MALI_SUSPEND_WAIT_NS;
        unsigned int retries=0;
        while (error==kIOReturnBusy && gpud_platform_uptime_ns()<until && !gpud_should_stop()) {
            gpud_sleep_us(10000);
            retries++;
            memset(info,0,sizeof(*info)); size=sizeof(*info);
            error=IOConnectCallMethod(client,selector,&input,1,NULL,0,NULL,NULL,info,&size);
        }
        if (retries) fprintf(stderr,"pie-gpud: Mali clock range busy retries=%u result=%#x\n",retries,error);
        if (error==kIOReturnBusy) {
            __atomic_add_fetch(&clock_busy_events,1,__ATOMIC_ACQ_REL);
        }
    }
    if (error || size!=sizeof(*info) || info->version!=kPIEGfxABIVersion || info->size!=size || info->clock!=clock ||
        (info->flags&~(kPIEGfxClockStateKnown|kPIEGfxClockStateOn)) ||
        ((info->flags&kPIEGfxClockStateOn) && !(info->flags&kPIEGfxClockStateKnown))) return -EIO;
    return 0;
}
int gpud_platform_clock_get(unsigned int clock,unsigned int query,struct gpud_clock_info *result)
{
    memset(result,0,sizeof(*result));
    if (clock>=kPIEGfxClockCount || query>GPUD_CLOCK_RANGE) return -EINVAL;
    if (query==GPUD_CLOCK_RANGE && clock==kPIEGfxClockGPU && gpud_target(kPIEGfxTargetMali,NULL) &&
        !gpud_target_available(kPIEGfxTargetMali)) return -ENODEV;
    PIEGfxClockInfo info;
    int error=clock_reply(clock,query==GPUD_CLOCK_RANGE?kPIEGfxClockRange:kPIEGfxClockGet,&info);
    if (error) return error;
    result->rate_hz=info.rateHz;
    result->minimum_hz=info.minimumHz;
    result->maximum_hz=info.maximumHz;
    result->flags=(info.flags&kPIEGfxClockStateKnown?GPUD_CLOCK_STATE_KNOWN:0)|(info.flags&kPIEGfxClockStateOn?GPUD_CLOCK_STATE_ON:0);
    return 0;
}
int gpud_platform_clock_set_rate(unsigned int clock,unsigned long long rate_hz)
{
    return firmware_clock_write(kPIEGfxClockSet,clock,rate_hz,NULL);
}
int gpud_platform_clock_set_state(unsigned int clock,int on,unsigned int *state)
{
    if (on!=0 && on!=1) return -EINVAL;
    return firmware_clock_write(kPIEGfxClockSetState,clock,(uint64_t)on,state);
}
int gpud_platform_display_handoff(void)
{
    return IOConnectCallStructMethod(gpud_display_connection(),kPIEGfxNotifyDisplayDone,NULL,0,NULL,NULL)?-EIO:0;
}
unsigned long long gpud_platform_gpu_power_epoch(void)
{
    return __atomic_load_n(&clock_busy_events,__ATOMIC_ACQUIRE)+gpud_gpu_suspend_notices();
}
int gpud_platform_gpu_power(unsigned int operation,unsigned int *state)
{
    if (state) *state=kPIEGfxUnknown;
    unsigned int target=gpud_gpu_active_target();
    int status;
    if (target==kPIEGfxTargetV3D) {
        if (operation<=GPUD_POWER_QUERY) status=gpud_platform_v3d_power(operation,state);
        else if (operation==GPUD_POWER_HOLD) status=v3d_hold(0,state,1);
        else if (operation==GPUD_POWER_RELEASE) status=v3d_hold(1,state,0);
        else return -EOPNOTSUPP;
    } else if (target==kPIEGfxTargetMali) {
        if (operation<=GPUD_POWER_QUERY) status=gpud_platform_mali_power(operation,state);
        else if (operation==GPUD_POWER_SUSPEND) return gpud_platform_mali_suspend();
        else return -EOPNOTSUPP;
    } else if (target==kPIEGfxTargetAdreno) {
        if (operation>GPUD_POWER_QUERY) return -EOPNOTSUPP;
        status=gpud_platform_adreno_power(operation,state);
    } else return -ENODEV;
    if (!status && operation==GPUD_POWER_ON) {
        status=gpud_gpu_measure_dma();
        if (status && target==kPIEGfxTargetAdreno) {
            int off=gpud_platform_adreno_power(GPUD_POWER_OFF,state);
            fprintf(stderr,"pie-gpud: Adreno target check failed status=%d; power off status=%d\n",status,off);
        }
    }
    return status;
}
