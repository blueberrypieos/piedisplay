/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "gpud_settings.h"
static pthread_mutex_t settings_lock = PTHREAD_MUTEX_INITIALIZER;
static struct gpud_settings current;
static char changed[GPUD_SETTINGS_OUTPUTS][GPUD_SETTINGS_NAME];
static unsigned int changed_next;
int gpud_settings_load(void)
{
    struct gpud_settings loaded = {0};
    int fd = open(GPUD_SETTINGS_PATH, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        int error = errno;
        if (error != ENOENT) fprintf(stderr, "pie-gpud: settings %s open errno=%d; using auto\n", GPUD_SETTINGS_PATH, error);
        pthread_mutex_lock(&settings_lock); current = loaded; pthread_mutex_unlock(&settings_lock);
        return error == ENOENT ? 0 : -error;
    }
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid || (st.st_mode & 022) || st.st_nlink != 1 || st.st_size > 4096) {
        fprintf(stderr, "pie-gpud: settings %s is not a root-owned private file; using auto\n", GPUD_SETTINGS_PATH);
        close(fd);
        pthread_mutex_lock(&settings_lock); current = loaded; pthread_mutex_unlock(&settings_lock);
        return -EPERM;
    }
    FILE *file = fdopen(fd, "r");
    if (!file) { close(fd); return -EIO; }
    char line[256];
    unsigned int number = 0;
    while (fgets(line, sizeof(line), file)) {
        number++;
        if (!strchr(line, '\n') && !feof(file)) {
            int next = fgetc(file);
            if (next != EOF && next != '\n') {
                while ((next = fgetc(file)) != EOF && next != '\n');
                fprintf(stderr, "pie-gpud: settings %s line %u ignored\n", GPUD_SETTINGS_PATH, number);
                continue;
            }
        }
        if (gpud_settings_line(line, &loaded))
            fprintf(stderr, "pie-gpud: settings %s line %u ignored\n", GPUD_SETTINGS_PATH, number);
    }
    fclose(file);
    fprintf(stderr, "pie-gpud: settings gpu-clock=%llu display-modes=%u\n", loaded.gpu_clock_hz, loaded.output_count);
    pthread_mutex_lock(&settings_lock); current = loaded; pthread_mutex_unlock(&settings_lock);
    return 0;
}
void gpud_settings_get(struct gpud_settings *settings)
{
    pthread_mutex_lock(&settings_lock); *settings = current; pthread_mutex_unlock(&settings_lock);
}
static void sync_directory(void)
{
    char directory[] = GPUD_SETTINGS_PATH;
    int fd = open(dirname(directory), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int error = fd < 0 || fsync(fd) ? errno : 0;
    if (fd >= 0 && close(fd) && !error) error = errno;
    if (error) fprintf(stderr, "pie-gpud: settings %s directory sync errno=%d\n", GPUD_SETTINGS_PATH, error);
}
static int save(const struct gpud_settings *next)
{
    char text[GPUD_SETTINGS_TEXT];
    int length = gpud_settings_format(next, text, sizeof(text));
    if (length < 0) return length;
    if (!length) {
        if (unlink(GPUD_SETTINGS_PATH)) return errno == ENOENT ? 0 : -errno;
        sync_directory();
        return 0;
    }
    char directory[] = GPUD_SETTINGS_PATH;
    if (mkdir(dirname(directory), 0755) && errno != EEXIST) return -errno;
    char temporary[] = GPUD_SETTINGS_PATH ".XXXXXX";
    int fd = mkstemp(temporary);
    if (fd < 0) return -errno;
    int error = 0;
    errno = 0;
    if (fchmod(fd, 0644) || write(fd, text, (size_t)length) != length || fsync(fd)) error = errno ? -errno : -EIO;
    if (close(fd) && !error) error = -EIO;
    if (!error && rename(temporary, GPUD_SETTINGS_PATH)) error = -errno;
    if (error) unlink(temporary);
    else sync_directory();
    return error;
}
static int update(const struct gpud_settings *next)
{
    int error = save(next);
    if (!error) current = *next;
    fprintf(stderr, "pie-gpud: settings saved gpu-clock=%llu display-modes=%u result=%d\n", next->gpu_clock_hz, next->output_count, error);
    return error;
}
int gpud_settings_set_gpu_clock(unsigned long long hz)
{
    pthread_mutex_lock(&settings_lock);
    struct gpud_settings next = current;
    next.gpu_clock_hz = hz;
    int error = update(&next);
    pthread_mutex_unlock(&settings_lock);
    return error;
}
int gpud_settings_set_gpu_memory(unsigned int item, unsigned long long bytes)
{
    pthread_mutex_lock(&settings_lock);
    struct gpud_settings next = current;
    next.gpu_memory[item] = bytes;
    int error = update(&next);
    pthread_mutex_unlock(&settings_lock);
    return error;
}
int gpud_settings_set_display_mode(const char *output, const struct gpud_display_mode_setting *mode)
{
    pthread_mutex_lock(&settings_lock);
    struct gpud_settings next = current;
    int error = gpud_settings_output_set(&next, output, mode);
    char text[48];
    gpud_settings_mode_format(mode, text, sizeof(text));
    if (error) fprintf(stderr, "pie-gpud: settings display-mode %.31s=%s result=%d\n", output, text, error);
    else error = update(&next);
    pthread_mutex_unlock(&settings_lock);
    return error;
}
void gpud_settings_note_change(const char *output)
{
    pthread_mutex_lock(&settings_lock);
    unsigned int i = 0;
    for (; i < GPUD_SETTINGS_OUTPUTS && changed[i][0]; i++)
        if (!strncmp(changed[i], output, GPUD_SETTINGS_NAME)) {
            pthread_mutex_unlock(&settings_lock);
            return;
        }
    if (i == GPUD_SETTINGS_OUTPUTS) {
        i = changed_next;
        changed_next = (changed_next + 1) % GPUD_SETTINGS_OUTPUTS;
    }
    memcpy(changed[i], output, strlen(output) + 1);
    pthread_mutex_unlock(&settings_lock);
}
int gpud_settings_changed(const char *output)
{
    int found = 0;
    pthread_mutex_lock(&settings_lock);
    for (unsigned int i = 0; !found && i < GPUD_SETTINGS_OUTPUTS && changed[i][0]; i++)
        found = !strncmp(changed[i], output, GPUD_SETTINGS_NAME);
    pthread_mutex_unlock(&settings_lock);
    return found;
}
