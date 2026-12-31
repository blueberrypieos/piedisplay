/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "gpud.h"

static volatile sig_atomic_t interrupted, adreno_powered, granted, extended;
static volatile unsigned long long began;
_Static_assert(__atomic_always_lock_free(sizeof(interrupted), 0), "signal flag must be lock-free");
_Static_assert(__atomic_always_lock_free(sizeof(began), 0), "stop time must be lock-free");

static unsigned long long monotonic_ns(void)
{
    struct timespec time;
    if (clock_gettime(CLOCK_MONOTONIC, &time)) return 0;
    return (unsigned long long)time.tv_sec * 1000000000ULL + time.tv_nsec;
}

static void stop_signal(int signal)
{
    (void)signal;
    int saved_errno = errno;
    if (!__atomic_exchange_n(&interrupted, 1, __ATOMIC_SEQ_CST)) {
        __atomic_store_n(&began, monotonic_ns(), __ATOMIC_SEQ_CST);
        if (gpud_shutdown_adreno_powered()) __atomic_store_n(&granted, 1, __ATOMIC_SEQ_CST);
        alarm(GPUD_SHUTDOWN_SECONDS);
    }
    errno = saved_errno;
}

static unsigned int seconds_left(void)
{
    unsigned long long start = __atomic_load_n(&began, __ATOMIC_SEQ_CST), now = monotonic_ns();
    unsigned long long passed = start && now > start ? now - start : 0;
    unsigned long long limit = GPUD_SHUTDOWN_ADRENO_SECONDS * 1000000000ULL + 100000000ULL;
    if (passed < GPUD_SHUTDOWN_SECONDS * 1000000000ULL) passed = GPUD_SHUTDOWN_SECONDS * 1000000000ULL;
    return passed < limit ? (unsigned int)((limit - passed) / 1000000000ULL) : 0;
}

static void deadline_signal(int signal)
{
    (void)signal;
    int saved_errno = errno;
    if (!extended && (gpud_shutdown_adreno_powered() || __atomic_load_n(&granted, __ATOMIC_SEQ_CST))) {
        unsigned int left = seconds_left();
        extended = 1;
        __atomic_store_n(&granted, 1, __ATOMIC_SEQ_CST);
        if (left) {
            alarm(left);
            errno = saved_errno;
            return;
        }
    }
    kill(getpid(), SIGKILL);
    _exit(124);
}

int gpud_should_stop(void)
{
    return __atomic_load_n(&interrupted, __ATOMIC_SEQ_CST) != 0;
}

void gpud_shutdown_adreno(int powered)
{
    __atomic_store_n(&adreno_powered, powered != 0, __ATOMIC_SEQ_CST);
    if (powered && gpud_should_stop()) __atomic_store_n(&granted, 1, __ATOMIC_SEQ_CST);
}

void gpud_shutdown_log(void)
{
    if (gpud_should_stop() && __atomic_load_n(&granted, __ATOMIC_SEQ_CST))
        fprintf(stderr, "pie-gpud: the stop had %d s because the Adreno had power\n", GPUD_SHUTDOWN_ADRENO_SECONDS);
}

int gpud_shutdown_adreno_powered(void)
{
    return __atomic_load_n(&adreno_powered, __ATOMIC_SEQ_CST);
}

int gpud_shutdown_install(void)
{
    struct sigaction deadline = { .sa_handler = deadline_signal };
    struct sigaction stop = { .sa_handler = stop_signal };
    sigemptyset(&deadline.sa_mask);
    sigemptyset(&stop.sa_mask);
    sigaddset(&stop.sa_mask, SIGINT);
    sigaddset(&stop.sa_mask, SIGTERM);
    if (sigaction(SIGALRM, &deadline, NULL) ||
        sigaction(SIGINT, &stop, NULL) || sigaction(SIGTERM, &stop, NULL))
        return -1;
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    sigaddset(&signals, SIGALRM);
    return sigprocmask(SIG_UNBLOCK, &signals, NULL);
}

static int shutdown_test(int signal, int stalled)
{
    int ready[2];
    if (pipe(ready)) {
        fprintf(stderr, "pie-gpud: selftest-shutdown: FAIL pipe errno=%d expected=0\n", errno);
        return 1;
    }
    pid_t child = fork();
    if (!child) {
        close(ready[0]);
        char value = gpud_shutdown_install() ? 'E' : 'R';
        sigset_t blocked, previous;
        sigemptyset(&blocked);
        sigaddset(&blocked, SIGINT);
        sigaddset(&blocked, SIGTERM);
        if (sigprocmask(SIG_BLOCK, &blocked, &previous)) value = 'E';
        if (write(ready[1], &value, 1) != 1 || value != 'R') _exit(125);
        close(ready[1]);
        while (stalled || !gpud_should_stop()) sigsuspend(&previous);
        _exit(0);
    }
    close(ready[1]);
    if (child < 0) {
        int error = errno;
        close(ready[0]);
        fprintf(stderr, "pie-gpud: selftest-shutdown: FAIL fork pid=%d expected positive errno=%d\n", child, error);
        return 1;
    }
    char value = 0;
    ssize_t received;
    do { received = read(ready[0], &value, 1); } while (received < 0 && errno == EINTR);
    close(ready[0]);
    unsigned long long start = monotonic_ns();
    int sent = start && received == 1 && value == 'R' ? kill(child, signal) : -1;
    int repeated = 0, repeat_result = 0, status = 0;
    pid_t waited = 0;
    unsigned long long elapsed = 0;
    unsigned long long limit = stalled ? 6000000000ULL : 1000000000ULL;
    unsigned long long minimum = stalled ? 4900000000ULL : 0;
    while (!sent && elapsed < limit) {
        waited = waitpid(child, &status, WNOHANG);
        if (waited == child || (waited < 0 && errno != EINTR)) break;
        unsigned long long now = monotonic_ns();
        if (!now) { sent = -1; break; }
        elapsed = now - start;
        if (stalled && !repeated && elapsed >= 2000000000ULL) {
            repeat_result = kill(child, signal);
            repeated = 1;
        }
        struct timespec delay = { .tv_nsec = 10000000 };
        nanosleep(&delay, NULL);
    }
    elapsed = monotonic_ns() - start;
    int expected_signal = stalled ? SIGKILL : 0;
    int actual_signal = waited == child && WIFSIGNALED(status) ? WTERMSIG(status) : 0;
    int actual_exit = waited == child && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    int passed = !sent && waited == child && elapsed >= minimum && elapsed <= limit &&
        (!stalled ? actual_exit == 0 : actual_signal == SIGKILL && repeated && !repeat_result);
    if (waited != child) {
        kill(child, SIGKILL);
        while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    }
    fprintf(stderr, "pie-gpud: selftest-shutdown: %s signal=%d stalled=%d ready_bytes=%ld expected=1 ready=%d expected=%d send=%d expected=0 waited=%d expected=%d term_signal=%d expected=%d exit=%d expected=%d elapsed_ns=%llu minimum_ns=%llu maximum_ns=%llu repeated=%d expected=%d repeat_result=%d expected=0 deadline_seconds=%d\n",
        passed ? "PASS" : "FAIL", signal, stalled, (long)received, value, 'R', sent,
        waited, child, actual_signal, expected_signal, actual_exit, stalled ? -1 : 0,
        elapsed, minimum, limit, repeated, stalled, repeat_result, GPUD_SHUTDOWN_SECONDS);
    return !passed;
}

int gpud_selftest_shutdown(void)
{
    unsigned int failed = shutdown_test(SIGINT, 0);
    failed += shutdown_test(SIGTERM, 0);
    failed += shutdown_test(SIGTERM, 1);
    fprintf(stderr, "pie-gpud: selftest-shutdown: %u passed, %u failed\n", 3 - failed, failed);
    return failed != 0;
}
