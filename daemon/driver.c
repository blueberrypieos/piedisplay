/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include "gpud.h"
#include "gpud_fatal.h"
#include "gpud_driver_host.h"
#include "gpud_gpu_account.h"
#include "gpud_gpu_backend.h"
#include "gpud_timeline.h"

static int graphics_started;
static int builtin_runtime_stop(void) { return gpud_threads_drain(5000000000ULL) ? -EBUSY : 0; }
static int builtin_error(int error) { return error; }
static int builtin_command(int argc, char **argv)
{
    (void)argc;
    fprintf(stderr, "pie-gpud: the driver has no command %s\n", argv[0]);
    return 64;
}
static void builtin_console_quiesce(void) {}
static int builtin_console_status(unsigned int *outputs) { *outputs = 0; return -ENODEV; }
static int builtin_console_waiting(void) { return 0; }
static unsigned long long builtin_console_short_count(void) { return 0; }
static void builtin_console_defer(int defer) { (void)defer; }
static int builtin_console_pending(void) { return 0; }

static int gpu_initialize(void) { return -ENODEV; }
static int gpu_open(unsigned int client_class, struct gpud_gpu_account *account, void **session)
{
    (void)client_class; (void)account;
    *session = NULL;
    return -ENODEV;
}
static int gpu_call(void *session, struct gpud_gpu_call *call, const struct gpud_gpu_surface_ref *surface,
    const unsigned int *timeline_ports, struct gpud_gpu_result_data *reply)
{
    (void)session; (void)call; (void)surface; (void)timeline_ports; (void)reply;
    return -ENODEV;
}
static void gpu_cancel(void *session) { (void)session; }
static int gpu_poll(void *session, unsigned long long *job, unsigned long long *cookie, int *result)
{
    (void)session; (void)job; (void)cookie; (void)result;
    return 0;
}
static void gpu_publish_outputs(void *session) { (void)session; }
static int gpu_idle(void *session) { (void)session; return 1; }
static int gpu_close(void *session) { (void)session; return 0; }
static int gpu_collect(void) { return 0; }
static int gpu_quiet(void) { return 1; }
static unsigned long long gpu_maintenance_due(unsigned long long now) { (void)now; return ~0ULL; }
static unsigned long long gpu_input_due(void) { return ~0ULL; }
static void gpu_check_inputs(void *session) { (void)session; }
static int gpu_shutdown(void) { return 0; }
static void gpu_stats(struct gpud_gpu_stats *stats) { memset(stats, 0, sizeof(*stats)); }
static int gpu_wait_begin(void *session, unsigned int handle, void **wait)
{
    (void)session; (void)handle;
    *wait = NULL;
    return -ENODEV;
}
static int gpu_wait_ready(void *wait) { (void)wait; return 1; }
static void gpu_wait_end(void *wait) { (void)wait; }
static int gpu_state_set(unsigned int state, int error) { (void)state; (void)error; return 0; }
static int gpu_device_error(void) { return 0; }
static int gpu_suspend(unsigned long long deadline) { (void)deadline; return 0; }
static int gpu_resume(unsigned int flags) { (void)flags; return 0; }
static int gpu_info_none(struct gpud_driver_gpu_info *info)
{
    memset(info, 0, sizeof(*info));
    info->target = GPUD_GPU_TARGET_NONE;
    return -ENODEV;
}

static const struct gpud_driver_gpu builtin_gpu = {
    gpu_initialize, gpu_open, gpu_call, gpu_cancel, gpu_poll, gpu_publish_outputs, gpu_idle, gpu_close,
    gpu_collect, gpu_quiet, gpu_maintenance_due, gpu_input_due, gpu_check_inputs, gpu_shutdown, gpu_stats,
    gpu_wait_begin, gpu_wait_ready, gpu_wait_end, gpu_state_set, gpu_device_error,
    gpu_suspend, gpu_resume, gpu_info_none, NULL,
};
static const struct gpud_driver builtin = {
    .abi = GPUD_DRIVER_ABI_VERSION, .size = sizeof(struct gpud_driver), .name = "none", .minor = GPUD_DRIVER_ABI_MINOR,
    .runtime_stop = builtin_runtime_stop, .error = builtin_error,
    .command = builtin_command, .console_quiesce = builtin_console_quiesce,
    .console_status = builtin_console_status, .console_check = builtin_console_status,
    .console_waiting = builtin_console_waiting, .console_short_count = builtin_console_short_count,
    .console_defer = builtin_console_defer, .console_pending = builtin_console_pending, .gpu = &builtin_gpu,
};

struct candidate {
    void *handle;
    struct gpud_driver table;
    unsigned int slot, accepted, failed, runtime, graphics, hook, stuck;
    const struct candidate *group;
    char path[GPUD_PLATFORM_PATH_SIZE];
};
enum { ROLE_DISPLAY, ROLE_GPU, ROLE_COUNT };
static const unsigned int role_bits[ROLE_COUNT] = { GPUD_DRIVER_ROLE_DISPLAY, GPUD_DRIVER_ROLE_GPU };
static const char *const role_names[ROLE_COUNT] = { "display", "gpu" };
static struct candidate candidates[GPUD_DRIVER_MAX];
static unsigned int candidate_count;
static struct candidate *roles[ROLE_COUNT];
static struct candidate *commander;
static void (*thread_hooks[GPUD_DRIVER_MAX])(void);
static int gpu_usable, builtin_runtime;
static struct candidate *runtime_order[GPUD_DRIVER_MAX], *graphics_order[GPUD_DRIVER_MAX];
static unsigned int runtime_count, graphics_count;
static struct gpud_driver_gpu_info gpu_info = { .target = GPUD_GPU_TARGET_NONE };

static int display_valid(const struct gpud_driver_display *d)
{
    const struct gpud_display_ops *o = d->ops;
    return o && d->start && d->stop && o->generation && o->outputs && o->planes && o->check && o->commit &&
        o->hud_swap && o->poll && o->acquire;
}
static const char *display_problem(const struct gpud_driver_display *d)
{
    if (!display_valid(d)) return "incomplete display backend";
    if (d->capabilities & ~GPUD_DRIVER_DISPLAY_CAPS) return "display capabilities not declarable";
    if (!d->ops->vblank != !d->ops->vblank_arm) return "display vblank needs both vblank and vblank_arm";
    return NULL;
}
static int gpu_valid(const struct gpud_driver_gpu *g)
{
    const void *const fns[] = { g->initialize, g->open, g->call, g->cancel, g->poll, g->publish_outputs, g->idle,
        g->close, g->collect, g->quiet, g->maintenance_due, g->input_due, g->check_inputs, g->shutdown, g->stats,
        g->wait_begin, g->wait_ready, g->wait_end, g->state_set, g->device_error,
        g->suspend, g->resume, g->info };
    for (unsigned int i = 0; i < sizeof(fns) / sizeof(fns[0]); i++) if (!fns[i]) return 0;
    return 1;
}
const char *gpud_driver_check(const struct gpud_driver *d)
{
    if (!d) return "no driver for this ABI";
    if (d->abi != GPUD_DRIVER_ABI_VERSION) return "ABI version differs";
    if (d->size < GPUD_DRIVER_V1_SIZE) return "driver table too small";
    if (!d->name || !d->name[0]) return "driver has no name";
    if (d->roles & ~(GPUD_DRIVER_ROLE_DISPLAY | GPUD_DRIVER_ROLE_GPU)) return "unknown driver role";
    if (d->display_count > GPUD_DRIVER_MAX_DISPLAYS || (d->display_count && !d->displays)) return "invalid display list";
    if ((d->roles & GPUD_DRIVER_ROLE_DISPLAY) && !d->display_count) return "display role without a display";
    for (unsigned int i = 0; i < d->display_count; i++) {
        const char *problem = display_problem(&d->displays[i]);
        if (problem) return problem;
    }
    if ((d->roles & GPUD_DRIVER_ROLE_GPU) && !d->gpu) return "GPU role without a GPU backend";
    if (d->gpu && !gpu_valid(d->gpu)) return "incomplete GPU backend";
    if ((d->console_status || d->console_check) && !(d->console_status && d->console_check)) return "incomplete console hooks";
    if (!d->clock_get != !d->clock_set) return "GPU clock needs clock_get and clock_set";
    if (d->size >= offsetof(struct gpud_driver, group) + sizeof(d->group) && d->group && !d->group[0])
        return "driver group has no name";
    if (d->gpu && (d->size < offsetof(struct gpud_driver, minor) + sizeof(d->minor) || d->minor < GPUD_DRIVER_GPU_MINOR))
        return "GPU backend predates timeline failure";
    return NULL;
}
static int by_name(const struct dirent **a, const struct dirent **b) { return strcmp((*a)->d_name, (*b)->d_name); }
static int bundle_name(const struct dirent *entry)
{
    size_t length = strlen(entry->d_name);
    return entry->d_name[0] != '.' && length > 7 && !strcmp(entry->d_name + length - 7, ".bundle");
}
static char none_directory[GPUD_PLATFORM_PATH_SIZE] = GPUD_DRIVER_DIRECTORY;
static char none_reason[GPUD_PLATFORM_PATH_SIZE] = "no driver was opened";
__attribute__((format(printf, 1, 2))) static void none_because(const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(none_reason, sizeof(none_reason), format, arguments);
    va_end(arguments);
}
static char display_none[4 * GPUD_PLATFORM_PATH_SIZE];
static void role_none(unsigned int role, const char *reason)
{
    if (role == ROLE_DISPLAY) {
        snprintf(display_none, sizeof(display_none), "pie-gpud: display driver none loaded from %s: %s\n", none_directory, reason);
        return;
    }
    fprintf(stderr, "pie-gpud: %s driver none loaded from %s: %s\n", role_names[role], none_directory, reason);
}
void gpud_drivers_none(void)
{
    for (unsigned int role = 0; role < ROLE_COUNT; role++) role_none(role, none_reason);
}
void gpud_display_report(const char *builtin)
{
    if (builtin) fprintf(stderr, "pie-gpud: display %s (built in)\n", builtin);
    else if (display_none[0]) fputs(display_none, stderr);
    display_none[0] = 0;
}
static int scan(const char *directory, struct dirent ***names)
{
    snprintf(none_directory, sizeof(none_directory), "%s", directory);
    int count = scandir(directory, names, bundle_name, by_name);
    if (count < 0) {
        if (errno == ENOENT) none_because("the directory is missing");
        else none_because("the directory is unreadable errno=%d", errno);
        return 0;
    }
    if (!count) none_because("the directory has no bundles");
    return count;
}
unsigned int gpud_drivers_present(const char *directory)
{
    struct dirent **names = NULL;
    int count = scan(directory, &names);
    for (int i = 0; i < count; i++) free(names[i]);
    free(names);
    return (unsigned int)count;
}
static const char *open_bundle(struct candidate *c, void **result, const void **base)
{
    *result = NULL;
    void *handle = dlopen(c->path, RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        const char *error = dlerror();
        snprintf(none_reason, sizeof(none_reason), "%s", error ? error : "unknown error");
        return none_reason;
    }
    const struct gpud_driver *(*entry)(unsigned int) =
        (const struct gpud_driver *(*)(unsigned int))dlsym(handle, "gpud_driver_entry");
    const struct gpud_driver *driver = entry ? GPUD_AS(c, entry(GPUD_DRIVER_ABI_VERSION)) : NULL;
    const char *problem = !entry ? "no gpud_driver_entry" : !driver ? "no driver for this ABI" :
        driver->abi != GPUD_DRIVER_ABI_VERSION ? "ABI version differs" :
        driver->size < GPUD_DRIVER_V1_SIZE ? "driver table too small" : NULL;
    if (!problem) {
        memset(&c->table, 0, sizeof(c->table));
        memcpy(&c->table, driver, GPUD_DRIVER_V1_SIZE);
#define LATER(field) \
        if (driver->size >= offsetof(struct gpud_driver, field) + sizeof(c->table.field)) c->table.field = driver->field
        LATER(command_check);
        LATER(group);
        LATER(minor);
        LATER(clock_get);
        LATER(clock_set);
#undef LATER
        problem = gpud_driver_check(&c->table);
    }
    if (problem) {
        dlclose(handle);
        return problem;
    }
    Dl_info image;
    *base = dladdr((const void *)entry, &image) ? image.dli_fbase : NULL;
    *result = handle;
    return NULL;
}
static void starts_note(void);
static void starts_calling(const char *name);
static const char *bundle_file(const struct candidate *c) { return strrchr(c->path, '/') + 1; }
unsigned int gpud_drivers_open(const char *directory)
{
    struct dirent **names = NULL;
    int count = scan(directory, &names);
    for (int i = 0; i < count; i++) {
        struct candidate *c = &candidates[candidate_count];
        if (candidate_count >= GPUD_DRIVER_MAX ||
            (size_t)snprintf(c->path, sizeof(c->path), "%s/%s", directory, names[i]->d_name) >= sizeof(c->path)) {
            fprintf(stderr, "pie-gpud: driver %s/%s skipped\n", directory, names[i]->d_name);
            free(names[i]);
            continue;
        }
        free(names[i]);
        const void *base = NULL;
        starts_calling(bundle_file(c));
        const char *problem = open_bundle(c, &c->handle, &base);
        starts_calling(NULL);
        if (problem) {
            fprintf(stderr, "pie-gpud: driver %s not used: %s\n", c->path, problem);
            continue;
        }
        c->slot = candidate_count;
        c->accepted = c->failed = c->runtime = c->graphics = c->hook = c->stuck = 0;
        const struct candidate *group = c;
        for (unsigned int j = 0; j < candidate_count && group == c; j++)
            if (c->table.group && candidates[j].table.group && !strcmp(c->table.group, candidates[j].table.group))
                group = candidates[j].group;
        __atomic_store_n(&c->group, group, __ATOMIC_RELEASE);
        gpud_fatal_image(c->slot, c->path, base);
        fprintf(stderr, "pie-gpud: driver %s mapped from %s at %p\n", c->table.name, c->path, base);
        candidate_count++;
    }
    free(names);
    if (count && !candidate_count) none_because("every bundle failed to load");
    return candidate_count;
}
static void role_text(unsigned int mask, char *text, size_t size)
{
    snprintf(text, size, "%s%s%s", mask & GPUD_DRIVER_ROLE_DISPLAY ? "display" : "",
        mask == (GPUD_DRIVER_ROLE_DISPLAY | GPUD_DRIVER_ROLE_GPU) ? "," : "",
        mask & GPUD_DRIVER_ROLE_GPU ? "gpu" : mask ? "" : "none");
}
int gpud_drivers_list(const char *directory)
{
    struct dirent **names = NULL;
    int count = scan(directory, &names);
    if (!count) printf("no drivers in %s: %s\n", directory, none_reason);
    for (int i = 0; i < count; i++) {
        struct candidate c;
        memset(&c, 0, sizeof(c));
        if ((size_t)snprintf(c.path, sizeof(c.path), "%s/%s", directory, names[i]->d_name) >= sizeof(c.path)) {
            printf("%s/%s: not used: path too long\n", directory, names[i]->d_name);
            free(names[i]);
            continue;
        }
        free(names[i]);
        void *handle;
        const void *base;
        const char *problem = open_bundle(&c, &handle, &base);
        if (problem) {
            printf("%s: not used: %s\n", c.path, problem);
            continue;
        }
        char text[16];
        role_text(c.table.roles, text, sizeof(text));
        printf("%s: driver %s roles %s priority %d loads\n", c.path, c.table.name, text, c.table.priority);
    }
    free(names);
    return 0;
}
static void hooks_publish(void)
{
    for (unsigned int i = 0; i < GPUD_DRIVER_MAX; i++) {
        void (*hook)(void) = NULL;
        if (i < candidate_count && candidates[i].hook) {
            hook = candidates[i].table.thread_exit;
            for (unsigned int j = 0; j < i && hook; j++)
                if (candidates[j].hook && candidates[j].table.thread_exit == hook) hook = NULL;
        }
        __atomic_store_n(&thread_hooks[i], hook, __ATOMIC_RELEASE);
    }
}
static void gpu_none(void)
{
    gpu_info_none(&gpu_info);
    gpu_usable = 0;
    gpud_gpu_target_set(GPUD_GPU_TARGET_NONE);
}
static int gpu_setup(struct candidate *c)
{
    starts_calling(bundle_file(c));
    int result = GPUD_AS(c, c->table.gpu->info(&gpu_info));
    starts_calling(NULL);
    if (gpu_info.backend.driver != GPUD_GPU_DRIVER_V3D && gpu_info.backend.driver != GPUD_GPU_DRIVER_PANFROST) {
        gpu_info.backend.driver = GPUD_GPU_DRIVER_VENDOR;
        memset(gpu_info.backend.name, 0, sizeof(gpu_info.backend.name));
        snprintf((char *)gpu_info.backend.name, sizeof(gpu_info.backend.name), "%s", c->table.name);
    }
    gpu_usable = !result && gpud_gpu_target_set(gpu_info.target);
    if (!gpu_usable) {
        fprintf(stderr, "pie-gpud: driver %s GPU unavailable result=%d target=%u\n", c->table.name, result, gpu_info.target);
        gpu_none();
    }
    return gpu_usable;
}
static void select_role(unsigned int role)
{
    struct candidate *chosen = NULL;
    while (!chosen) {
        for (unsigned int i = 0; i < candidate_count; i++) {
            struct candidate *c = &candidates[i];
            if (!(c->accepted & role_bits[role]) || (c->failed & role_bits[role])) continue;
            if (!chosen || c->table.priority > chosen->table.priority) chosen = c;
        }
        if (!chosen) break;
        if (role == ROLE_GPU && !gpu_setup(chosen)) {
            chosen->failed |= role_bits[role];
            chosen = NULL;
        }
    }
    roles[role] = chosen;
    if (role == ROLE_GPU && !chosen) gpu_none();
    if (role == ROLE_DISPLAY) display_none[0] = 0;
    if (chosen) fprintf(stderr, "pie-gpud: %s driver %s loaded from %s\n", role_names[role], chosen->table.name, chosen->path);
    else if (!candidate_count) role_none(role, none_reason);
    else role_none(role, "no driver accepted this role");
}
static int selected(const struct candidate *c)
{
    for (unsigned int role = 0; role < ROLE_COUNT; role++) if (roles[role] == c) return 1;
    return c == commander;
}
void gpud_drivers_probe(void)
{
    for (unsigned int i = 0; i < candidate_count; i++) {
        struct candidate *c = &candidates[i];
        for (unsigned int role = 0; role < ROLE_COUNT; role++) {
            if (!(c->table.roles & role_bits[role])) continue;
            starts_calling(bundle_file(c));
            int result = c->table.probe ? GPUD_AS(c, c->table.probe(role_bits[role])) : 1;
            starts_calling(NULL);
            if (result == 1) c->accepted |= role_bits[role];
            else if (!result) fprintf(stderr, "pie-gpud: driver %s from %s declines the %s role\n", c->table.name, c->path, role_names[role]);
            else fprintf(stderr, "pie-gpud: driver %s from %s declines the %s role result=%d\n",
                c->table.name, c->path, role_names[role], result);
        }
    }
    for (unsigned int role = 0; role < ROLE_COUNT; role++) select_role(role);
    starts_note();
}
int gpud_drivers_command(const char *name)
{
    for (unsigned int i = 0; i < candidate_count; i++) {
        struct candidate *c = &candidates[i];
        if (strcmp(c->table.name, name)) continue;
        commander = c;
        fprintf(stderr, "pie-gpud: driver %s from %s takes the command\n", c->table.name, c->path);
        return 1;
    }
    fprintf(stderr, "pie-gpud: no driver named %s in %s\n", name, none_directory);
    return 0;
}
void gpud_driver_command_setup(void)
{
    if (!commander) return;
    commander->hook = 1;
    hooks_publish();
    if (commander->table.roles & GPUD_DRIVER_ROLE_DISPLAY) roles[ROLE_DISPLAY] = commander;
    if (commander->table.gpu && gpu_setup(commander)) roles[ROLE_GPU] = commander;
}
int gpud_driver_command_check(int argc, char **argv)
{
    return commander && commander->table.command_check ? GPUD_AS(commander, commander->table.command_check(argc, argv)) : 0;
}
static int runtime_begin(struct candidate *c);
static int runtime_stop(struct candidate *c);
int gpud_driver_command(int argc, char **argv)
{
    struct candidate *c = commander;
    int (*command)(int, char **) = c && c->table.command ? c->table.command : builtin_command;
    const char *name = c ? c->table.name : "none";
    if (c && !c->runtime) {
        int error = runtime_begin(c);
        if (error) {
            fprintf(stderr, "pie-gpud: driver %s command %s: runtime start failed result=%d\n", name, argv[0], error);
            if (runtime_stop(c)) fprintf(stderr, "pie-gpud: driver %s runtime did not stop\n", name);
            return 70;
        }
    }
    int status = 70;
    if (gpud_irq_start()) fprintf(stderr, "pie-gpud: driver %s command %s: interrupt delivery did not start\n", name, argv[0]);
    else status = GPUD_AS(c, command(argc, argv));
    gpud_irq_stop();
    if (c && c->runtime && runtime_stop(c)) {
        fprintf(stderr, "pie-gpud: driver %s command %s: runtime did not stop\n", name, argv[0]);
        if (!status) status = 1;
    }
    return status;
}
static const struct gpud_driver *display_driver(void) { return roles[ROLE_DISPLAY] ? &roles[ROLE_DISPLAY]->table : &builtin; }
static const struct gpud_driver_gpu *gpu(void) { return roles[ROLE_GPU] && gpu_usable ? roles[ROLE_GPU]->table.gpu : &builtin_gpu; }
const struct gpud_driver *gpud_display_driver(void) { return display_driver(); }
int gpud_driver_loaded(void) { return roles[ROLE_DISPLAY] || roles[ROLE_GPU]; }
int gpud_driver_console(void) { return roles[ROLE_DISPLAY] && roles[ROLE_DISPLAY]->table.console_status; }
const void *gpud_display_owner(void) { return roles[ROLE_DISPLAY]; }
const void *gpud_driver_group(const void *owner)
{
    uintptr_t at = (uintptr_t)owner, first = (uintptr_t)candidates;
    if (at < first || at >= first + sizeof(candidates) || (at - first) % sizeof(candidates[0])) return owner;
    const struct candidate *group = __atomic_load_n(&((const struct candidate *)owner)->group, __ATOMIC_ACQUIRE);
    return group ? group : owner;
}
static const void *gpu_owner(void) { return roles[ROLE_GPU] && gpu_usable ? roles[ROLE_GPU] : NULL; }
int gpud_driver_error(int error)
{
    const struct gpud_driver *d = display_driver();
    return d->error ? GPUD_AS(roles[ROLE_DISPLAY], d->error(error)) : error;
}
static int gpu_result(int error)
{
    if (error >= 0 || !roles[ROLE_GPU] || !gpu_usable || !roles[ROLE_GPU]->table.error) return error;
    return -GPUD_AS(roles[ROLE_GPU], roles[ROLE_GPU]->table.error(-error));
}
void gpud_driver_reset(void)
{
    for (unsigned int i = 0; i < candidate_count; i++) {
        gpud_fatal_image(candidates[i].slot, NULL, NULL);
        dlclose(candidates[i].handle);
    }
    memset(candidates, 0, sizeof(candidates));
    candidate_count = runtime_count = graphics_count = 0;
    roles[ROLE_DISPLAY] = roles[ROLE_GPU] = commander = NULL;
    builtin_runtime = graphics_started = 0;
    hooks_publish();
    gpu_none();
}

static void order_add(struct candidate **order, unsigned int *count, struct candidate *c)
{
    for (unsigned int i = 0; i < *count; i++) if (order[i] == c) return;
    order[(*count)++] = c;
}
static void order_remove(struct candidate **order, unsigned int *count, struct candidate *c)
{
    for (unsigned int i = 0; i < *count; i++) {
        if (order[i] != c) continue;
        memmove(&order[i], &order[i + 1], (*count - i - 1) * sizeof(order[0]));
        (*count)--;
        return;
    }
}
static int irq_teardown(void)
{
    for (unsigned int i = 0; i < candidate_count; i++) if (candidates[i].graphics) return -EBUSY;
    gpud_irq_stop();
    return 0;
}
static int runtime_begin(struct candidate *c)
{
    c->hook = c->runtime = 1;
    hooks_publish();
    int error = c->table.runtime_start ? GPUD_AS(c, c->table.runtime_start()) : 0;
    if (!error) order_add(runtime_order, &runtime_count, c);
    return error;
}
static int runtime_stop(struct candidate *c)
{
    if (irq_teardown()) return -EBUSY;
    int error = GPUD_AS(c, (c->table.runtime_stop ? c->table.runtime_stop : builtin_runtime_stop)());
    if (error) return error;
    c->runtime = 0;
    order_remove(runtime_order, &runtime_count, c);
    return 0;
}
static int graphics_stop(struct candidate *c)
{
    int error = c->table.graphics_stop ? GPUD_AS(c, c->table.graphics_stop()) : 0;
    if (error && error != GPUD_DRIVER_SCANOUT_KEPT) return error;
    c->graphics = 0;
    order_remove(graphics_order, &graphics_count, c);
    return error;
}
static int graphics_stop_all(int *kept)
{
    int error = 0;
    *kept = 0;
    for (unsigned int i = graphics_count; i-- > 0;) {
        int result = graphics_stop(graphics_order[i]);
        if (result == GPUD_DRIVER_SCANOUT_KEPT) *kept = 1;
        else if (result && !error) error = result;
    }
    return error;
}
static void strand(struct candidate *c)
{
    c->stuck = 1;
    c->failed = c->accepted;
    if (c->graphics) order_add(graphics_order, &graphics_count, c);
    if (c->runtime) order_add(runtime_order, &runtime_count, c);
    for (unsigned int role = 0; role < ROLE_COUNT; role++) {
        if (roles[role] != c) continue;
        roles[role] = NULL;
        if (role == ROLE_GPU) gpu_none();
        if (role == ROLE_DISPLAY)
            snprintf(display_none, sizeof(display_none), "pie-gpud: display driver none: its driver did not stop, so no other driver takes the role\n");
        else
            fprintf(stderr, "pie-gpud: gpu driver none: its driver did not stop, so no other driver takes the role\n");
    }
}
static void fail_driver(struct candidate *c, const char *stage, int error)
{
    fprintf(stderr, "pie-gpud: driver %s %s failed result=%d; its roles fall back\n", c->table.name, stage, error);
    int stopped = 0, kept = 0, running = c->graphics || graphics_count;
    if (c->graphics) {
        stopped = graphics_stop(c);
        if (stopped == GPUD_DRIVER_SCANOUT_KEPT) kept = 1, stopped = 0;
    }
    int others_kept;
    int others = graphics_stop_all(&others_kept);
    if (running && !stopped && !others && !kept && !others_kept) gpud_retire_buffers();
    for (unsigned int i = 0; i < graphics_count; i++) if (graphics_order[i] != c) {
        fprintf(stderr, "pie-gpud: driver %s graphics did not stop for the fallback\n", graphics_order[i]->table.name);
        strand(graphics_order[i]);
    }
    int runtime = c->runtime && !stopped ? runtime_stop(c) : 0;
    if (stopped || runtime) {
        fprintf(stderr, "pie-gpud: driver %s unwind graphics=%d runtime=%d\n", c->table.name, stopped, runtime);
        strand(c);
    } else {
        c->hook = 0;
        c->failed = c->accepted;
        for (unsigned int role = 0; role < ROLE_COUNT; role++) if (roles[role] == c) select_role(role);
    }
    hooks_publish();
    starts_note();
}
static int runtimes_start(void)
{
    for (unsigned int i = 0; i < candidate_count; i++) {
        struct candidate *c = &candidates[i];
        if (!selected(c) || c->runtime || c->stuck) continue;
        if (irq_teardown()) {
            fprintf(stderr, "pie-gpud: driver %s runtime waits for retained graphics to stop\n", c->table.name);
            return -EBUSY;
        }
        int error = runtime_begin(c);
        if (error) {
            fail_driver(c, "runtime start", error);
            i = (unsigned int)-1;
        }
    }
    return 0;
}
int gpud_runtime_start(void)
{
    int error = runtimes_start();
    builtin_runtime = !gpud_driver_loaded();
    return error;
}
int gpud_runtime_stop(void)
{
    int error = 0;
    if (irq_teardown()) return -EBUSY;
    for (unsigned int i = runtime_count; i-- > 0;)
        if (runtime_stop(runtime_order[i])) error = -EBUSY;
    if (builtin_runtime && builtin_runtime_stop()) error = -EBUSY;
    builtin_runtime = 0;
    return error;
}
int gpud_graphics_start(void)
{
    for (int restart = 1; restart;) {
        restart = 0;
        int error = runtimes_start();
        if (error) return error;
        if (gpud_irq_start()) return -EIO;
        for (unsigned int i = 0; i < candidate_count && !restart; i++) {
            struct candidate *c = &candidates[i];
            if (!selected(c) || c->graphics || c->stuck) continue;
            if (!c->runtime) {
                restart = 1;
                continue;
            }
            c->graphics = 1;
            error = c->table.graphics_start ? GPUD_AS(c, c->table.graphics_start()) : 0;
            if (error) {
                fail_driver(c, "graphics start", error);
                restart = 1;
            } else {
                order_add(graphics_order, &graphics_count, c);
            }
        }
    }
    builtin_runtime = !gpud_driver_loaded();
    graphics_started = 1;
    return 0;
}
int gpud_graphics_stop(void)
{
    int kept;
    int error = graphics_stop_all(&kept);
    if (error) return error;
    graphics_started = 0;
    irq_teardown();
    if (!kept) gpud_retire_buffers();
    return 0;
}
int gpud_graphics_ready(void)
{
    for (unsigned int i = 0; i < candidate_count; i++)
        if (selected(&candidates[i]) && candidates[i].table.graphics_ready &&
            GPUD_AS(&candidates[i], candidates[i].table.graphics_ready())) return 1;
    return graphics_started;
}
void gpud_driver_thread_exit(void)
{
    for (unsigned int i = 0; i < GPUD_DRIVER_MAX; i++) {
        void (*hook)(void) = __atomic_load_n(&thread_hooks[i], __ATOMIC_ACQUIRE);
        if (hook) GPUD_AS_VOID(&candidates[i], hook());
    }
}
#define CONSOLE(field) (display_driver()->field ? display_driver()->field : builtin.field)
void gpud_console_quiesce(void) { GPUD_AS_VOID(roles[ROLE_DISPLAY], CONSOLE(console_quiesce)()); }
int gpud_console_status(unsigned int *outputs) { return GPUD_AS(roles[ROLE_DISPLAY], CONSOLE(console_status)(outputs)); }
int gpud_console_check(unsigned int *outputs) { return GPUD_AS(roles[ROLE_DISPLAY], CONSOLE(console_check)(outputs)); }
int gpud_console_waiting(void) { return GPUD_AS(roles[ROLE_DISPLAY], CONSOLE(console_waiting)()); }
unsigned long long gpud_console_short_count(void) { return GPUD_AS(roles[ROLE_DISPLAY], CONSOLE(console_short_count)()); }
void gpud_console_defer(int defer) { GPUD_AS_VOID(roles[ROLE_DISPLAY], CONSOLE(console_defer)(defer)); }
int gpud_console_pending(void) { return GPUD_AS(roles[ROLE_DISPLAY], CONSOLE(console_pending)()); }
#undef CONSOLE

static const char *start_marker;
static unsigned int starts_seen;
static int start_counted, start_release;
#define START_NAME_SIZE (3 * GPUD_PLATFORM_PATH_SIZE)
static char start_names[GPUD_DRIVER_MAX * START_NAME_SIZE];
static int start_incomplete;
static int starts_write(unsigned int starts)
{
    if (!starts) {
        if (!unlink(start_marker) || errno == ENOENT) return 0;
        fprintf(stderr, "pie-gpud: driver start marker %s not removed errno=%d\n", start_marker, errno);
        return -1;
    }
    char directory[GPUD_PLATFORM_PATH_SIZE];
    snprintf(directory, sizeof(directory), "%s", start_marker);
    char *slash = strrchr(directory, '/');
    if (slash && slash != directory) {
        *slash = 0;
        if (mkdir(directory, 0755) && errno != EEXIST)
            fprintf(stderr, "pie-gpud: driver start marker directory %s errno=%d\n", directory, errno);
    }
    int fd = open(start_marker, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    static char text[sizeof(start_names) + 32];
    int length = snprintf(text, sizeof(text), "%u%s%s%s\n", starts, start_names[0] ? " " : "", start_names,
        start_incomplete ? " %" : "");
    if (fd < 0 || write(fd, text, (size_t)length) != length)
        fprintf(stderr, "pie-gpud: driver start marker %s not written errno=%d\n", start_marker, errno);
    if (fd >= 0) close(fd);
    return 0;
}
static void starts_add(const char *name)
{
    char token[START_NAME_SIZE];
    size_t length = 0;
    for (const unsigned char *p = (const unsigned char *)name; *p && length + 4 <= sizeof(token); p++) {
        if (*p > ' ' && *p < 0x7f && *p != '%') token[length++] = (char)*p;
        else length += (size_t)snprintf(token + length, sizeof(token) - length, "%%%02X", *p);
    }
    token[length] = 0;
    for (const char *p = start_names; (p = strstr(p, token)); p += length)
        if ((p == start_names || p[-1] == ' ') && (!p[length] || p[length] == ' ')) return;
    size_t used = strlen(start_names);
    if (used + length + 2 > sizeof(start_names)) {
        fprintf(stderr, "pie-gpud: driver start marker %s is full; bundle %s not recorded\n", start_marker, token);
        start_incomplete = 1;
        return;
    }
    snprintf(start_names + used, sizeof(start_names) - used, used ? " %s" : "%s", token);
}
static void starts_calling(const char *name)
{
    static size_t saved_length;
    static int saved_incomplete;
    if (!start_marker || !start_counted) return;
    if (name) {
        saved_length = strlen(start_names);
        saved_incomplete = start_incomplete;
        starts_add(name);
    } else {
        start_names[saved_length] = 0;
        start_incomplete = saved_incomplete;
    }
    starts_write(starts_seen + 1);
}
static void starts_note(void)
{
    if (!start_marker || !start_counted) return;
    for (unsigned int role = 0; role < ROLE_COUNT; role++) if (roles[role]) starts_add(bundle_file(roles[role]));
    starts_write(starts_seen + 1);
}
static void starts_read(FILE *file)
{
    static char line[sizeof(start_names) + 32];
    if (!fgets(line, sizeof(line), file)) return;
    char *end;
    unsigned long starts = strtoul(line, &end, 10);
    if (end == line) return;
    starts_seen = starts > UINT32_MAX ? UINT32_MAX : (unsigned int)starts;
    char *names = end + strspn(end, " \t");
    size_t length = strcspn(names, "\n");
    if ((!names[length] && !feof(file)) || length >= sizeof(start_names)) {
        start_incomplete = 1;
        if (length >= sizeof(start_names)) length = sizeof(start_names) - 1;
        while (length && names[length] != ' ') length--;
    }
    while (length && names[length - 1] == ' ') length--;
    names[length] = 0;
    if (!strcmp(names, "%") || (length >= 2 && !strcmp(names + length - 2, " %"))) {
        start_incomplete = 1;
        length = length > 1 ? length - 2 : 0;
        names[length] = 0;
    }
    memcpy(start_names, names, length + 1);
}
int gpud_driver_starts_check(const char *marker)
{
    start_marker = marker;
    start_counted = 0;
    starts_seen = 0;
    start_release = 0;
    start_names[0] = 0;
    start_incomplete = 0;
    FILE *file = fopen(marker, "r");
    if (file) {
        starts_read(file);
        fclose(file);
    }
    if (starts_seen >= GPUD_DRIVER_START_LIMIT) {
        fprintf(stderr, "pie-gpud: drivers skipped after %u starts that did not finish; active drivers: %s%s; remove %s to try them again\n",
            starts_seen, start_names[0] ? start_names : "none", start_incomplete ? " and more not recorded" : "", marker);
        none_because("skipped after %u starts that did not finish", starts_seen);
        return 0;
    }
    return 1;
}
void gpud_driver_starts_begin(void)
{
    if (!start_marker || start_counted || starts_seen >= GPUD_DRIVER_START_LIMIT) return;
    starts_write(starts_seen + 1);
    start_counted = 1;
}
static void starts_undo(void)
{
    if (!start_marker || !start_counted) return;
    starts_write(starts_seen);
    start_counted = 0;
}
void gpud_driver_starts_release(void) { start_release = start_counted; }
void gpud_driver_starts_finish(int clean)
{
    if (clean && start_release) starts_undo();
    start_release = 0;
}
int gpud_driver_starts_settle(unsigned long long began_ns, unsigned long long now_ns, int gpu_initialized)
{
    if (!start_marker || !gpu_initialized || now_ns < began_ns ||
        now_ns - began_ns < GPUD_DRIVER_STABLE_SECONDS * 1000000000ULL) return 0;
    int kept = (start_counted || starts_seen) && starts_write(0);
    if (!kept && (start_counted || starts_seen))
        fprintf(stderr, "pie-gpud: driver start marker %s cleared after a stable run\n", start_marker);
    start_marker = NULL;
    start_counted = 0;
    starts_seen = 0;
    return !kept;
}
#define GPU(call) GPUD_AS(gpu_owner(), gpu()->call)
#define GPU_VOID(call) GPUD_AS_VOID(gpu_owner(), gpu()->call)
int gpud_gpu_initialize(void)
{
    int error = gpu() != &builtin_gpu ? gpud_gpu_limits_start() : 0;
    return error ? error : gpu_result(GPU(initialize()));
}
int gpud_gpu_open(unsigned int client_class, struct gpud_gpu_account *account, void **session)
{
    return gpu_result(GPU(open(client_class, account, session)));
}
int gpud_gpu_call(void *session, struct gpud_gpu_call *call, const struct gpud_gpu_surface_ref *surface,
    const unsigned int *timeline_ports, struct gpud_gpu_result_data *reply)
{
    return gpu_result(GPU(call(session, call, surface, timeline_ports, reply)));
}
unsigned int gpud_gpu_private_check(const struct gpud_gpu_call *call)
{
    if (!gpu()->private_check) return GPUD_GPU_NOTSUP;
    static const unsigned char codes[] = { GPUD_GPU_OK, GPUD_GPU_PERM, GPUD_GPU_NOENT, GPUD_GPU_IO, GPUD_GPU_BIG,
        GPUD_GPU_NOMEM, GPUD_GPU_ACCESS, GPUD_GPU_FAULT, GPUD_GPU_BUSY, GPUD_GPU_NODEV, GPUD_GPU_INVALID, GPUD_GPU_NOSPC,
        GPUD_GPU_RANGE, GPUD_GPU_TIME, GPUD_GPU_NOTSUP, GPUD_GPU_TIMEDOUT, GPUD_GPU_CANCELLED };
    int result = GPU(private_check(call));
    for (unsigned int i = 0; i < sizeof(codes); i++) if (result == codes[i]) return (unsigned int)result;
    return GPUD_GPU_INVALID;
}
void gpud_gpu_cancel(void *session) { GPU_VOID(cancel(session)); }
int gpud_gpu_poll(void *session, unsigned long long *job, unsigned long long *cookie, int *result)
{
    int ready = GPU(poll(session, job, cookie, result));
    if (ready > 0) *result = gpu_result(*result);
    return gpu_result(ready);
}
void gpud_gpu_publish_outputs(void *session) { GPU_VOID(publish_outputs(session)); }
int gpud_gpu_idle(void *session) { return GPU(idle(session)); }
int gpud_gpu_close(void *session) { return gpu_result(GPU(close(session))); }
int gpud_gpu_collect(void) { return gpu_result(GPU(collect())); }
int gpud_gpu_quiet(void) { return GPU(quiet()); }
unsigned long long gpud_gpu_maintenance_due(unsigned long long now) { return GPU(maintenance_due(now)); }
unsigned long long gpud_gpu_input_due(void) { return GPU(input_due()); }
void gpud_gpu_check_inputs(void *session) { GPU_VOID(check_inputs(session)); }
int gpud_gpu_shutdown(void) { return gpu_result(GPU(shutdown())); }
void gpud_gpu_stats(struct gpud_gpu_stats *stats) { GPU_VOID(stats(stats)); }
int gpud_gpu_wait_begin(void *session, unsigned int handle, void **wait) { return gpu_result(GPU(wait_begin(session, handle, wait))); }
int gpud_gpu_wait_ready(void *wait) { return gpu_result(GPU(wait_ready(wait))); }
void gpud_gpu_wait_end(void *wait) { GPU_VOID(wait_end(wait)); }
int gpud_gpu_state_set(unsigned int state, int error) { return gpu_result(GPU(state_set(state, error))); }
int gpud_gpu_device_error(void) { return gpu_result(GPU(device_error())); }
static const struct candidate *clock_owner(void)
{
    const struct candidate *c = gpu_owner();
    return c && c->table.clock_get && c->table.clock_set ? c : NULL;
}
int gpud_gpu_clock_get(struct gpud_driver_clock *clock)
{
    memset(clock, 0, sizeof(*clock));
    const struct candidate *c = clock_owner();
    if (!c) return -ENOTSUP;
    int error = gpu_result(GPUD_AS(c, c->table.clock_get(clock)));
    if (!error && (clock->count > GPUD_DRIVER_CLOCK_PRESETS || !clock->count)) error = -EIO;
    for (unsigned int i = 1; !error && i < clock->count; i++) if (clock->presets[i] <= clock->presets[i - 1]) error = -EIO;
    return error;
}
int gpud_gpu_clock_set(unsigned long long rate_hz)
{
    const struct candidate *c = clock_owner();
    return c ? gpu_result(GPUD_AS(c, c->table.clock_set(rate_hz))) : -ENOTSUP;
}
static int suspend_quiesce(unsigned long long deadline) { return gpu_result(GPU(suspend(deadline))); }
static int suspend_resume(unsigned int flags)
{
    if (gpu() == &builtin_gpu) return gpu_resume(flags);
    if (flags & GPUD_GPU_RESUME_LOST) gpud_device_fail(GPUD_DEVICE_GPU);
    unsigned long long before = gpud_gpu_resume_reset_count();
    gpud_gpu_resume_scope(1);
    int error = gpu_result(GPU(resume(flags)));
    gpud_gpu_resume_scope(0);
    unsigned long long after = gpud_gpu_resume_reset_count();
    if (after != before)
        fprintf(stderr, "pie-gpud: GPU resume resets=%llu total_resume_resets=%llu; not counted as GPU resets\n",
            after - before, after);
    return error;
}
static unsigned long long suspend_now(void) { return gpud_platform_uptime_ns(); }
int gpud_gpu_suspend_run(void)
{
    static const struct gpud_gpu_suspend_ops ops = { suspend_quiesce, gpud_gpu_suspend_ack, suspend_resume, suspend_now };
    return gpud_gpu_suspend_step(&ops);
}
int gpud_gpu_available(void) { return gpu_usable; }
const struct gpud_driver_gpu_info *gpud_gpu_info(void) { return &gpu_info; }
