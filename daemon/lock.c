/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/file.h>
#include <sys/stat.h>
#include "gpud.h"
#include "gpud_lock.h"

static int lock_fd = -1;

static int owned(int fd, const char *path, mode_t mode)
{
    struct stat st;
    uid_t owner = geteuid();
    gid_t group = getegid();
    if (fstat(fd, &st)) return -errno;
    if ((st.st_uid != owner || st.st_gid != group) && fchown(fd, owner, group)) {
        int error = errno;
        fprintf(stderr, "pie-gpud: %s not given to uid=%u errno=%d\n", path, (unsigned int)owner, error);
        return -error;
    }
    if ((st.st_mode & 07777) != mode && fchmod(fd, mode)) {
        int error = errno;
        fprintf(stderr, "pie-gpud: %s mode not set to %o errno=%d\n", path, (unsigned int)mode, error);
        return -error;
    }
    return 0;
}

int gpud_lock_take(const char *path, unsigned int wait_ms)
{
    if (lock_fd >= 0) return 0;
    char directory[256];
    snprintf(directory, sizeof(directory), "%s", path);
    char *slash = strrchr(directory, '/');
    if (slash && slash != directory) {
        *slash = 0;
        if (mkdir(directory, 0755) && errno != EEXIST)
            fprintf(stderr, "pie-gpud: lock directory %s errno=%d\n", directory, errno);
        int dir = open(directory, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        int error = dir < 0 ? -errno : owned(dir, directory, 0755);
        if (dir >= 0) close(dir);
        if (error) {
            fprintf(stderr, "pie-gpud: lock directory %s not usable errno=%d\n", directory, -error);
            return error;
        }
    }
    int fd = open(path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        int error = errno;
        fprintf(stderr, "pie-gpud: lock %s not opened errno=%d\n", path, error);
        return -error;
    }
    int error = owned(fd, path, 0600);
    if (error) {
        close(fd);
        return error;
    }
    unsigned int waited = 0;
    for (;;) {
        if (!flock(fd, LOCK_EX | LOCK_NB)) {
            if (waited) fprintf(stderr, "pie-gpud: lock %s taken after waited_ms=%u\n", path, waited);
            lock_fd = fd;
            return 0;
        }
        int error = errno;
        if (error != EWOULDBLOCK && error != EINTR) {
            fprintf(stderr, "pie-gpud: lock %s errno=%d\n", path, error);
            close(fd);
            return -error;
        }
        if (waited >= wait_ms || gpud_should_stop()) {
            fprintf(stderr, "pie-gpud: lock %s held by another pie-gpud after waited_ms=%u\n", path, waited);
            close(fd);
            return -EBUSY;
        }
        if (!waited) fprintf(stderr, "pie-gpud: lock %s held by another pie-gpud; waiting up to wait_ms=%u\n", path, wait_ms);
        struct timespec pause = { 0, (long)GPUD_LOCK_POLL_MS * 1000000L };
        nanosleep(&pause, NULL);
        waited += GPUD_LOCK_POLL_MS;
    }
}
