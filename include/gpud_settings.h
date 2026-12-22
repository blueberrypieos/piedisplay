/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_SETTINGS_H
#define GPUD_SETTINGS_H
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "pie/gpud_display.h"
#include "pie/gpud_gpu.h"
#ifndef GPUD_SETTINGS_PATH
#define GPUD_SETTINGS_PATH "/etc/pie/gpud-settings.conf"
#endif
#define GPUD_SETTINGS_MAX_HZ 10000000000ULL
#define GPUD_SETTINGS_MAX_MIB (1ULL << 20)
#define GPUD_SETTINGS_MAX_REFRESH 1000U
#define GPUD_SETTINGS_TEXT 1024U
#define GPUD_SETTINGS_OUTPUTS GPUD_DISPLAY_MAX_OUTPUTS
#define GPUD_SETTINGS_NAME 32U
struct gpud_settings_output {
    char name[GPUD_SETTINGS_NAME];
    struct gpud_display_mode_setting mode;
};
struct gpud_settings {
    unsigned long long gpu_clock_hz;
    unsigned long long gpu_memory[GPUD_GPU_MEMORY_ITEMS];
    unsigned int output_count;
    struct gpud_settings_output outputs[GPUD_SETTINGS_OUTPUTS];
};

static inline const char *gpud_settings_number(const char *text, unsigned long long limit, unsigned long long *value)
{
    unsigned long long n = 0;
    if (*text < '0' || *text > '9') return NULL;
    for (; *text >= '0' && *text <= '9'; text++) {
        n = n * 10 + (unsigned long long)(*text - '0');
        if (n > limit) return NULL;
    }
    *value = n;
    return text;
}
static inline const char *gpud_settings_memory_name(unsigned int item)
{
    static const char *const names[GPUD_GPU_MEMORY_ITEMS] = { "total", "program", "buffer" };
    return names[item];
}
static inline int gpud_settings_size(const char *text, unsigned long long *bytes)
{
    unsigned long long n;
    if (!(text = gpud_settings_number(text, GPUD_SETTINGS_MAX_MIB, &n)) || !n || (*text != 'M' && *text != 'G') || text[1]) return -EINVAL;
    if (*text == 'G') n *= 1024;
    if (n > GPUD_SETTINGS_MAX_MIB) return -EINVAL;
    *bytes = n << 20;
    return 0;
}
static inline int gpud_settings_mode_parse(const char *text, struct gpud_display_mode_setting *mode)
{
    unsigned long long width, height, refresh;
    memset(mode, 0, sizeof(*mode));
    if (!strcmp(text, "auto")) return 0;
    if (!(text = gpud_settings_number(text, 65535, &width)) || *text++ != 'x' ||
        !(text = gpud_settings_number(text, 65535, &height)) || *text++ != '@' ||
        !(text = gpud_settings_number(text, GPUD_SETTINGS_MAX_REFRESH, &refresh))) return -EINVAL;
    unsigned int flags = 0;
    if (*text == 'i') { flags = GPUD_DISPLAY_SETTING_INTERLACE; text++; }
    if (*text || !width || !height || !refresh) return -EINVAL;
    *mode = (struct gpud_display_mode_setting){ (unsigned int)width, (unsigned int)height, (unsigned int)refresh, flags };
    return 0;
}
static inline int gpud_settings_mode_valid(const struct gpud_display_mode_setting *mode)
{
    if (!mode->width && !mode->height && !mode->refresh && !mode->flags) return 1;
    return mode->width && mode->width <= 65535 && mode->height && mode->height <= 65535 && mode->refresh &&
        mode->refresh <= GPUD_SETTINGS_MAX_REFRESH && !(mode->flags & ~GPUD_DISPLAY_SETTING_INTERLACE);
}
static inline void gpud_settings_mode_format(const struct gpud_display_mode_setting *mode, char *text, size_t size)
{
    if (!mode->width) snprintf(text, size, "auto");
    else snprintf(text, size, "%ux%u@%u%s", mode->width, mode->height, mode->refresh,
        mode->flags & GPUD_DISPLAY_SETTING_INTERLACE ? "i" : "");
}
static inline void gpud_settings_mode_of(const struct gpud_display_mode *mode, struct gpud_display_mode_setting *setting)
{
    *setting = (struct gpud_display_mode_setting){ mode->hdisplay, mode->vdisplay, mode->vrefresh,
        mode->flags & GPUD_DISPLAY_SETTING_INTERLACE };
}
static inline int gpud_settings_mode_matches(const struct gpud_display_mode *mode, const struct gpud_display_mode_setting *setting)
{
    return setting->width && mode->hdisplay == setting->width && mode->vdisplay == setting->height &&
        mode->vrefresh == setting->refresh &&
        (mode->flags & GPUD_DISPLAY_SETTING_INTERLACE) == (setting->flags & GPUD_DISPLAY_SETTING_INTERLACE);
}
static inline int gpud_settings_mode_index(const struct gpud_display_output *output, const struct gpud_display_mode_setting *setting)
{
    unsigned int count = output->mode_count < GPUD_DISPLAY_MAX_MODES ? output->mode_count : GPUD_DISPLAY_MAX_MODES;
    int chosen = -1;
    for (unsigned int i = 0; i < count; i++)
        if (gpud_settings_mode_matches(&output->modes[i], setting) &&
            (chosen < 0 || (!(output->modes[chosen].type & GPUD_DISPLAY_MODE_PREFERRED) &&
                            (output->modes[i].type & GPUD_DISPLAY_MODE_PREFERRED)))) chosen = (int)i;
    return chosen;
}
static inline int gpud_settings_mode_apply(struct gpud_display_output *output, const struct gpud_display_mode_setting *setting)
{
    int chosen = gpud_settings_mode_index(output, setting);
    if (chosen < 0) return 0;
    unsigned int count = output->mode_count < GPUD_DISPLAY_MAX_MODES ? output->mode_count : GPUD_DISPLAY_MAX_MODES;
    for (unsigned int i = 0; i < count; i++) output->modes[i].type &= ~GPUD_DISPLAY_MODE_PREFERRED;
    output->modes[chosen].type |= GPUD_DISPLAY_MODE_PREFERRED;
    if (!output->enabled) memset(&output->current_mode, 0, sizeof(output->current_mode));
    return 1;
}
static inline int gpud_settings_name_valid(const char *name, size_t size)
{
    size_t i = 0;
    for (; i < size && name[i]; i++)
        if (!((name[i] >= 'a' && name[i] <= 'z') || (name[i] >= 'A' && name[i] <= 'Z') ||
              (name[i] >= '0' && name[i] <= '9') || name[i] == '.' || name[i] == '_' || name[i] == '-')) return 0;
    return i > 0 && i < size && i < GPUD_SETTINGS_NAME;
}
static inline const struct gpud_display_mode_setting *gpud_settings_output_mode(const struct gpud_settings *settings, const char *name)
{
    unsigned int count = settings->output_count < GPUD_SETTINGS_OUTPUTS ? settings->output_count : GPUD_SETTINGS_OUTPUTS;
    for (unsigned int i = 0; i < count; i++)
        if (!strncmp(settings->outputs[i].name, name, GPUD_SETTINGS_NAME)) return &settings->outputs[i].mode;
    return NULL;
}
static inline int gpud_settings_output_set(struct gpud_settings *settings, const char *name, const struct gpud_display_mode_setting *mode)
{
    if (!gpud_settings_name_valid(name, GPUD_SETTINGS_NAME) || !gpud_settings_mode_valid(mode)) return -EINVAL;
    unsigned int count = settings->output_count < GPUD_SETTINGS_OUTPUTS ? settings->output_count : GPUD_SETTINGS_OUTPUTS;
    unsigned int i = 0;
    while (i < count && strncmp(settings->outputs[i].name, name, GPUD_SETTINGS_NAME)) i++;
    if (!mode->width) {
        if (i == count) return 0;
        memmove(&settings->outputs[i], &settings->outputs[i + 1], (count - i - 1) * sizeof(settings->outputs[0]));
        memset(&settings->outputs[count - 1], 0, sizeof(settings->outputs[0]));
        settings->output_count = count - 1;
        return 0;
    }
    if (i == GPUD_SETTINGS_OUTPUTS) return -ENOSPC;
    memset(settings->outputs[i].name, 0, GPUD_SETTINGS_NAME);
    memcpy(settings->outputs[i].name, name, strlen(name));
    settings->outputs[i].mode = *mode;
    if (i == count) settings->output_count = count + 1;
    return 0;
}
static inline void gpud_settings_output_apply(struct gpud_display_output *output, const struct gpud_settings *settings, int fresh)
{
    const struct gpud_display_mode_setting *saved = gpud_settings_output_mode(settings, output->name);
    int applied = saved && gpud_settings_mode_apply(output, saved);
    if (fresh < 0 || !output->enabled || (!applied && !fresh)) return;
    unsigned int count = output->mode_count < GPUD_DISPLAY_MAX_MODES ? output->mode_count : GPUD_DISPLAY_MAX_MODES;
    for (unsigned int i = 0; i < count; i++) {
        if (!(output->modes[i].type & GPUD_DISPLAY_MODE_PREFERRED)) continue;
        if (memcmp(&output->current_mode, &output->modes[i], offsetof(struct gpud_display_mode, type)))
            memset(&output->current_mode, 0, sizeof(output->current_mode));
        return;
    }
}
static inline int gpud_settings_line(const char *line, struct gpud_settings *settings)
{
    while (*line == ' ' || *line == '\t') line++;
    if (!*line || *line == '\n' || *line == '#') return 0;
    char name[24], output[GPUD_SETTINGS_NAME + 1], value[48], tail;
    if (sscanf(line, "%23[a-z-] = %47s %c", name, value, &tail) == 2 && !strcmp(name, "gpu-clock")) {
        unsigned long long hz;
        const char *end = gpud_settings_number(value, GPUD_SETTINGS_MAX_HZ, &hz);
        if (!end || *end || !hz) return -EINVAL;
        settings->gpu_clock_hz = hz;
        return 0;
    }
    if (sscanf(line, "%23[a-z-] = %47s %c", name, value, &tail) == 2 && !strncmp(name, "gpu-memory-", 11)) {
        for (unsigned int i = 0; i < GPUD_GPU_MEMORY_ITEMS; i++)
            if (!strcmp(name + 11, gpud_settings_memory_name(i))) return gpud_settings_size(value, &settings->gpu_memory[i]);
        return -EINVAL;
    }
    if (sscanf(line, "%23[a-z-] %32[A-Za-z0-9._-] = %47s %c", name, output, value, &tail) == 3 && !strcmp(name, "display-mode")) {
        struct gpud_display_mode_setting mode;
        if (!gpud_settings_name_valid(output, sizeof(output)) || gpud_settings_mode_parse(value, &mode) || !mode.width) return -EINVAL;
        return gpud_settings_output_set(settings, output, &mode);
    }
    return -EINVAL;
}
static inline int gpud_settings_format(const struct gpud_settings *settings, char *text, size_t size)
{
    char mode[48];
    int length = 0;
    unsigned int count = settings->output_count < GPUD_SETTINGS_OUTPUTS ? settings->output_count : GPUD_SETTINGS_OUTPUTS;
    text[0] = 0;
    if (settings->gpu_clock_hz)
        length += snprintf(text + length, size - (size_t)length, "gpu-clock = %llu\n", settings->gpu_clock_hz);
    for (unsigned int i = 0; i < GPUD_GPU_MEMORY_ITEMS && (size_t)length < size; i++)
        if (settings->gpu_memory[i])
            length += snprintf(text + length, size - (size_t)length, "gpu-memory-%s = %lluM\n",
                gpud_settings_memory_name(i), settings->gpu_memory[i] >> 20);
    for (unsigned int i = 0; i < count && (size_t)length < size; i++) {
        if (!settings->outputs[i].mode.width) continue;
        gpud_settings_mode_format(&settings->outputs[i].mode, mode, sizeof(mode));
        length += snprintf(text + length, size - (size_t)length, "display-mode %.*s = %s\n",
            (int)GPUD_SETTINGS_NAME, settings->outputs[i].name, mode);
    }
    return (size_t)length < size ? length : -ENOSPC;
}

int gpud_settings_load(void);
void gpud_settings_get(struct gpud_settings *settings);
int gpud_settings_set_gpu_clock(unsigned long long hz);
int gpud_settings_set_gpu_memory(unsigned int item, unsigned long long bytes);
int gpud_settings_set_display_mode(const char *output, const struct gpud_display_mode_setting *mode);
void gpud_settings_note_change(const char *output);
int gpud_settings_changed(const char *output);
#endif
