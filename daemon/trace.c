/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "gpud_trace.h"
#include "gpud_platform_private.h"

#define TRACE_QUEUE_BYTES (128u * 1024u)
#define TRACE_SYNC_NS 1000000000ULL
#define TRACE_CLOSE_NS 2000000000ULL

static pthread_mutex_t trace_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t trace_wake = PTHREAD_COND_INITIALIZER;
static pthread_cond_t trace_done = PTHREAD_COND_INITIALIZER;
static int trace_enabled;
static int trace_dir = -1;
static char log_name[64];
static int log_fd = -1;
static int ring_fd = -1;
static char *ring;
static unsigned long long sequence;
static char queue_bytes[2][TRACE_QUEUE_BYTES];
static char *queue = queue_bytes[0];
static size_t queued;
static unsigned long long dropped;
static int stopping, writer_finished, log_failed;
static pthread_t writer;

static unsigned long long monotonic_ns(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now)) return 0;
    return (unsigned long long)now.tv_sec * 1000000000ULL + (unsigned long long)now.tv_nsec;
}

static struct timespec realtime_after(unsigned long long ns)
{
    struct timespec when;
    clock_gettime(CLOCK_REALTIME, &when);
    ns += (unsigned long long)when.tv_nsec;
    when.tv_sec += (time_t)(ns / 1000000000ULL);
    when.tv_nsec = (long)(ns % 1000000000ULL);
    return when;
}

static int write_all(int fd, const char *bytes, size_t length)
{
    while (length) {
        ssize_t written = write(fd, bytes, length);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            if (!written) errno = EIO;
            return -1;
        }
        bytes += written;
        length -= (size_t)written;
    }
    return 0;
}

static int sync_file(int fd)
{
    int result;
    do { result = fsync(fd); } while (result && errno == EINTR);
    return result ? errno : 0;
}

static int rotate_log(int fd, int dirty)
{
    char older[80];
    snprintf(older, sizeof(older), "%s.1", log_name);
    int failed = dirty ? sync_file(fd) : 0;
    if (!failed && renameat(trace_dir, log_name, trace_dir, older)) failed = errno;
    int next = -1;
    if (!failed) {
        do { next = openat(trace_dir, log_name, O_WRONLY|O_CREAT|O_EXCL|O_APPEND|O_NOFOLLOW|O_CLOEXEC, 0600); }
        while (next < 0 && errno == EINTR);
        if (next < 0) failed = errno;
    }
    if (failed) {
        fprintf(stderr, "pie-gpud: trace log rotation failed errno=%d; later records stay in the ring only\n", failed);
        return -1;
    }
    pthread_mutex_lock(&trace_lock);
    log_fd = next;
    pthread_mutex_unlock(&trace_lock);
    close(fd);
    return next;
}

static void *trace_writer(void *unused)
{
    (void)unused;
    unsigned long long sync_due = 0, written = 0;
    int dirty = 0;
    pthread_mutex_lock(&trace_lock);
    for (;;) {
        while (!queued && !dropped && !stopping && !(dirty && monotonic_ns() >= sync_due)) {
            if (dirty) {
                unsigned long long now = monotonic_ns();
                struct timespec until = realtime_after(sync_due > now ? sync_due - now : 0);
                pthread_cond_timedwait(&trace_wake, &trace_lock, &until);
            } else pthread_cond_wait(&trace_wake, &trace_lock);
        }
        char *batch = queue;
        size_t length = queued;
        unsigned long long lost = dropped;
        int finish = stopping;
        queue = batch == queue_bytes[0] ? queue_bytes[1] : queue_bytes[0];
        queued = 0;
        dropped = 0;
        int fd = log_failed ? -1 : log_fd;
        pthread_mutex_unlock(&trace_lock);
        if (lost) fprintf(stderr, "pie-gpud: trace dropped records=%llu queue_bytes=%u\n", lost, TRACE_QUEUE_BYTES);
        int failed = 0;
        if (fd >= 0 && length && written && written + length > GPUD_TRACE_LOG_BYTES) {
            fd = rotate_log(fd, dirty);
            dirty = 0;
            written = 0;
            if (fd < 0) failed = EIO;
        }
        if (fd >= 0 && length) {
            if (write_all(fd, batch, length)) failed = errno;
            else written += length;
            if (!failed && !dirty) {
                dirty = 1;
                sync_due = monotonic_ns() + TRACE_SYNC_NS;
            }
        }
        if (fd >= 0 && !failed && dirty && (finish || monotonic_ns() >= sync_due)) {
            failed = sync_file(fd);
            dirty = 0;
        }
        if (failed && fd >= 0)
            fprintf(stderr, "pie-gpud: trace log write failed errno=%d; later records stay in the ring only\n", failed);
        pthread_mutex_lock(&trace_lock);
        if (failed) log_failed = 1;
        if (finish && !queued) break;
    }
    writer_finished = 1;
    pthread_cond_broadcast(&trace_done);
    pthread_mutex_unlock(&trace_lock);
    return NULL;
}

static int run_file(const char *name, long *pid, unsigned long long *run)
{
    int used = 0;
    char suffix[8] = "";
    if (sscanf(name, "phases-%ld-%llu.%7[a-z.1]%n", pid, run, suffix, &used) != 3 || name[used]) return 0;
    char expected[80];
    snprintf(expected, sizeof(expected), "phases-%ld-%llu.%s", *pid, *run, suffix);
    return !strcmp(expected, name) && (!strcmp(suffix, "log") || !strcmp(suffix, "log.1") || !strcmp(suffix, "ring"));
}

#if defined(__MACH__)
#define TRACE_MTIME(status) ((status).st_mtimespec)
#else
#define TRACE_MTIME(status) ((status).st_mtim)
#endif
struct trace_run { long pid; unsigned long long run; struct timespec newest; };

static int older_run(const struct trace_run *a, const struct trace_run *b)
{
    if (a->newest.tv_sec != b->newest.tv_sec) return a->newest.tv_sec < b->newest.tv_sec;
    if (a->newest.tv_nsec != b->newest.tv_nsec) return a->newest.tv_nsec < b->newest.tv_nsec;
    return a->pid != b->pid ? a->pid < b->pid : a->run < b->run;
}

static void prune_runs(int dir)
{
    int listing = dup(dir);
    DIR *entries = listing >= 0 ? fdopendir(listing) : NULL;
    if (!entries) { if (listing >= 0) close(listing); return; }
    static struct trace_run runs[GPUD_TRACE_SCAN_RUNS];
    unsigned int count = 0;
    struct dirent *entry;
    while ((entry = readdir(entries))) {
        long pid;
        unsigned long long run;
        struct stat status;
        if (!run_file(entry->d_name, &pid, &run) || fstatat(dir, entry->d_name, &status, AT_SYMLINK_NOFOLLOW) ||
            !S_ISREG(status.st_mode)) continue;
        unsigned int i = 0;
        while (i < count && (runs[i].pid != pid || runs[i].run != run)) i++;
        if (i == count) {
            if (count == GPUD_TRACE_SCAN_RUNS) continue;
            runs[count++] = (struct trace_run){ .pid = pid, .run = run, .newest = TRACE_MTIME(status) };
        } else {
            struct trace_run candidate = { .pid = pid, .run = run, .newest = TRACE_MTIME(status) };
            if (older_run(&runs[i], &candidate)) runs[i].newest = TRACE_MTIME(status);
        }
    }
    closedir(entries);
    unsigned int removed = 0;
    while (count > GPUD_TRACE_KEEP_RUNS - 1) {
        unsigned int oldest = 0;
        for (unsigned int i = 1; i < count; i++) if (older_run(&runs[i], &runs[oldest])) oldest = i;
        static const char *const suffixes[] = { "log", "log.1", "ring" };
        for (unsigned int i = 0; i < 3; i++) {
            char name[80];
            snprintf(name, sizeof(name), "phases-%ld-%llu.%s", runs[oldest].pid, runs[oldest].run, suffixes[i]);
            unlinkat(dir, name, 0);
        }
        runs[oldest] = runs[--count];
        removed++;
    }
    if (removed) fprintf(stderr, "pie-gpud: trace removed runs=%u kept=%u\n", removed, count);
}

static int create_files(int dir, char *name, size_t size, int *log, int *ring_file)
{
    for (unsigned long long run = 0;; run++) {
        int length = snprintf(name, size, "phases-%ld-%llu.log", (long)getpid(), run);
        if (length <= 0 || (size_t)length + 1 >= size) { errno = ENAMETOOLONG; return -1; }
        int fd;
        do { fd = openat(dir, name, O_WRONLY|O_CREAT|O_EXCL|O_APPEND|O_NOFOLLOW|O_CLOEXEC, 0600); }
        while (fd < 0 && errno == EINTR);
        if (fd < 0 && errno == EEXIST) continue;
        if (fd < 0) return -1;
        char ring_name[80];
        snprintf(ring_name, sizeof(ring_name), "phases-%ld-%llu.ring", (long)getpid(), run);
        int ring_out;
        do { ring_out = openat(dir, ring_name, O_RDWR|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC, 0600); }
        while (ring_out < 0 && errno == EINTR);
        if (ring_out < 0) {
            int saved = errno;
            close(fd);
            unlinkat(dir, name, 0);
            if (saved == EEXIST) continue;
            errno = saved;
            return -1;
        }
        *log = fd;
        *ring_file = ring_out;
        return 0;
    }
}

int gpud_trace_open(void)
{
    const char *directory = getenv("GPUD_TRACE_DIR");
    if (!directory || !*directory) return 0;
    pthread_mutex_lock(&trace_lock);
    char name[64];
    int dir = -1, fd = -1, ring_out = -1;
    void *mapped = MAP_FAILED;
    if (log_fd >= 0 || ring || (stopping && !writer_finished)) { errno = EBUSY; goto fail; }
    dir = open(directory, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir >= 0) prune_runs(dir);
    if (dir < 0 || create_files(dir, name, sizeof(name), &fd, &ring_out)) goto fail;
    size_t ring_size = (size_t)GPUD_TRACE_RING_RECORDS * GPUD_TRACE_RECORD_BYTES;
    if (ftruncate(ring_out, (off_t)ring_size)) goto fail;
    mapped = mmap(NULL, ring_size, PROT_READ | PROT_WRITE, MAP_SHARED, ring_out, 0);
    if (mapped == MAP_FAILED) goto fail;
    for (unsigned int slot = 0; slot < GPUD_TRACE_RING_RECORDS; slot++) {
        char *record = (char *)mapped + (size_t)slot * GPUD_TRACE_RECORD_BYTES;
        memset(record, ' ', GPUD_TRACE_RECORD_BYTES - 1);
        record[GPUD_TRACE_RECORD_BYTES - 1] = '\n';
    }
    sigset_t all, previous;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &previous);
    stopping = writer_finished = log_failed = 0;
    queued = 0;
    dropped = 0;
    int created = pthread_create(&writer, NULL, trace_writer, NULL);
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    if (created) { errno = created; goto fail; }
    trace_dir = dir;
    snprintf(log_name, sizeof(log_name), "%s", name);
    log_fd = fd;
    ring_fd = ring_out;
    ring = mapped;
    sequence = 0;
    __atomic_store_n(&trace_enabled, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&trace_lock);
    gpud_phase("daemon.trace.open", 0, 0);
    fprintf(stderr, "pie-gpud: phase trace enabled file=%s ring_records=%u log_bytes=%llu kept_runs=%u\n",
        name, GPUD_TRACE_RING_RECORDS, (unsigned long long)GPUD_TRACE_LOG_BYTES, GPUD_TRACE_KEEP_RUNS);
    return 0;
fail:;
    int saved = errno;
    if (mapped != MAP_FAILED) munmap(mapped, (size_t)GPUD_TRACE_RING_RECORDS * GPUD_TRACE_RECORD_BYTES);
    if (ring_out >= 0) close(ring_out);
    if (fd >= 0) close(fd);
    if (dir >= 0) close(dir);
    pthread_mutex_unlock(&trace_lock);
    fprintf(stderr, "pie-gpud: trace open result=-1 expected=0 errno=%d\n", saved);
    errno = saved;
    return -1;
}

void gpud_phase(const char *phase, unsigned long long object, long long value)
{
    if (!__atomic_load_n(&trace_enabled, __ATOMIC_ACQUIRE)) return;
    struct timespec now;
    unsigned long long mono_ns = 0;
    if (!clock_gettime(CLOCK_MONOTONIC, &now))
        mono_ns = (unsigned long long)now.tv_sec * 1000000000ULL + (unsigned long long)now.tv_nsec;
    unsigned long long ns = gpud_platform_uptime_ns();
    unsigned long long thread = (unsigned long long)(uintptr_t)pthread_self();
    char line[GPUD_TRACE_RECORD_BYTES];
    pthread_mutex_lock(&trace_lock);
    if (!__atomic_load_n(&trace_enabled, __ATOMIC_RELAXED)) { pthread_mutex_unlock(&trace_lock); return; }
    int length = snprintf(line, sizeof(line), "n=%llu ns=%llu clock=uptime mono_ns=%llu pid=%ld thread=%llx phase=%s object=%llu value=%lld\n",
        sequence + 1, ns, mono_ns, (long)getpid(), thread, phase, object, value);
    if (length <= 0 || (size_t)length >= sizeof(line)) {
        dropped++;
        pthread_cond_signal(&trace_wake);
        pthread_mutex_unlock(&trace_lock);
        return;
    }
    char *record = ring + (size_t)(sequence % GPUD_TRACE_RING_RECORDS) * GPUD_TRACE_RECORD_BYTES;
    sequence++;
    __atomic_store_n(&record[0], ' ', __ATOMIC_RELEASE);
    memcpy(record + 1, line + 1, (size_t)length - 2);
    memset(record + length - 1, ' ', GPUD_TRACE_RECORD_BYTES - (size_t)length);
    __atomic_store_n(&record[0], 'n', __ATOMIC_RELEASE);
    if (queued + (size_t)length <= TRACE_QUEUE_BYTES) {
        memcpy(queue + queued, line, (size_t)length);
        if (!queued) pthread_cond_signal(&trace_wake);
        queued += (size_t)length;
    } else dropped++;
    pthread_mutex_unlock(&trace_lock);
}

int gpud_trace_close(void)
{
    pthread_mutex_lock(&trace_lock);
    if (!__atomic_load_n(&trace_enabled, __ATOMIC_RELAXED)) { pthread_mutex_unlock(&trace_lock); return 0; }
    __atomic_store_n(&trace_enabled, 0, __ATOMIC_RELEASE);
    stopping = 1;
    pthread_cond_signal(&trace_wake);
    struct timespec until = realtime_after(TRACE_CLOSE_NS);
    int waited = 0;
    while (!writer_finished && waited != ETIMEDOUT) waited = pthread_cond_timedwait(&trace_done, &trace_lock, &until);
    int finished = writer_finished, failed = log_failed;
    int fd = log_fd;
    log_fd = -1;
    pthread_mutex_unlock(&trace_lock);
    int result = 0;
    if (finished) {
        pthread_join(writer, NULL);
        if (close(fd)) result = -1;
    } else {
        pthread_detach(writer);
        fprintf(stderr, "pie-gpud: trace writer still blocked after close_ns=%llu; the log may lack the last records\n", TRACE_CLOSE_NS);
        result = -1;
    }
    size_t ring_size = (size_t)GPUD_TRACE_RING_RECORDS * GPUD_TRACE_RECORD_BYTES;
    if (msync(ring, ring_size, MS_ASYNC) || munmap(ring, ring_size) || close(ring_fd)) result = -1;
    pthread_mutex_lock(&trace_lock);
    ring = NULL;
    ring_fd = -1;
    if (finished && trace_dir >= 0) close(trace_dir);
    trace_dir = -1;
    pthread_mutex_unlock(&trace_lock);
    if (failed) result = -1;
    if (result) fprintf(stderr, "pie-gpud: trace close result=-1 expected=0 log_failed=%d writer_finished=%d\n", failed, finished);
    return result;
}
