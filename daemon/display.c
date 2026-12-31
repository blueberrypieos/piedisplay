/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gpud.h"
#include "gpud_darwin.h"
#include "gpud_display_backend.h"
#include "gpud_bootfb.h"
#include "gpud_rkvop.h"
#include "gpud_console_budget.h"
#include "gpud_sunxide.h"
#include "gpud_driver_host.h"
static const struct gpud_display_ops *backend;
static const struct gpud_driver_display *driven;
static int native_disabled,native_active,native_error,native_recovery,console_deferred;
static const void *display_owner(void) { return driven ? gpud_display_owner() : gpud_thread_owner(); }
static int driver_result(int error)
{
    return error<0?-gpud_driver_error(-error):error;
}
static int backend_result(int error)
{
    return driven?driver_result(error):error;
}
static int driven_console(void) { return driven && gpud_driver_console(); }
static int stop_driven(const struct gpud_driver_display *display)
{
    int error=GPUD_AS(gpud_display_owner(), display->stop());
    gpud_native_display_shown(error==GPUD_DRIVER_SCANOUT_KEPT);
    if (error==GPUD_DRIVER_SCANOUT_KEPT) return 0;
    if (!error) gpud_retire_buffers();
    return error;
}
static int start_driver_display(const struct gpud_driver_display *display)
{
    int error = driver_result(GPUD_AS(gpud_display_owner(), display->start()));
    if (error) { gpud_native_display_shown(0); return error; }
    int recovery=!!(gpud_device_info()->conditions&kPIEGfxConditionConsoleRecovery);
    if (!gpud_driver_console()) { backend=display->ops; driven=display; native_active=1; native_recovery=recovery; return 0; }
    unsigned int count = 0;
    error = driver_result(gpud_console_status(&count));
    int waiting = gpud_console_memory_short(error);
    if (!error || waiting || gpud_display_unrecovered()) {
        if (waiting)
            fprintf(stderr, "pie-gpud: console unavailable result=%d: display memory short; current mode kept, display offered to an owner, console retried every second\n", error);
        else if (error) gpud_console_quiesce();
        console_deferred = gpud_console_pending();
        backend = display->ops; driven=display; native_active=1; native_recovery=recovery; return 0;
    }
    stop_driven(display);
    return error;
}
void gpud_display_disable_native(void) { native_disabled=1; }
int gpud_display_start(void)
{
    if (backend) return -EBUSY;
    int error;
    if (native_disabled) goto copy;
    error = gpud_sunxide_start();
    if (!error) {
        backend = &gpud_sunxide_display_ops; native_active=1; native_recovery=gpud_sunxide_recovery();
        gpud_display_report(backend->name); return 0;
    }
    if (error != -ENODEV) {
        fprintf(stderr,"pie-gpud: %s refused before any display write result=%d. Using Copy\n",gpud_sunxide_display_ops.name,error);
        goto copy;
    }
    error = gpud_rkvop_start();
    if (!error) {
        backend = &gpud_rkvop_display_ops; native_active=1;
        native_recovery=!!(gpud_device_info()->conditions&kPIEGfxConditionConsoleRecovery);
        gpud_display_report("rkvop"); return 0;
    }
    const struct gpud_driver *driver=gpud_display_driver();
    for (unsigned int i=0;i<driver->display_count;i++)
        if (!start_driver_display(&driver->displays[i])) { gpud_display_report(NULL); return 0; }
copy:
    error = gpud_native_display_release();
    if (!error) error = gpud_bootfb_start();
    if (!error) backend = &gpud_copy_display_ops;
    gpud_display_report(error ? NULL : "copy");
    return error;
}
static int close_display(int terminal)
{
    if (backend==&gpud_copy_display_ops) return gpud_bootfb_close();
    if (native_active) {
        int local=backend && backend->close && driven?driver_result(GPUD_AS(display_owner(), backend->close())):0;
        unsigned int outputs=0;
        if (!terminal && driven_console() && gpud_console_memory_short(local) && gpud_console_waiting()) {
            fprintf(stderr,"pie-gpud: native display retained result=%d: console canvas unavailable, outputs blank, console retried every second\n",local);
            return 0;
        }
        if (!terminal && !local && driven_console() && !driver_result(gpud_console_status(&outputs)) && !outputs) {
            fprintf(stderr,"pie-gpud: native display retained with no connected outputs\n");
            return 0;
        }
        int stopped=backend==&gpud_rkvop_display_ops?gpud_rkvop_stop():driven?driver_result(stop_driven(driven)):
            backend==&gpud_sunxide_display_ops?gpud_sunxide_stop():0;
        if (local || stopped) fprintf(stderr,"pie-gpud: native display teardown local=%d stop=%d\n",local,stopped);
        native_active=0;
    }
    int released=gpud_native_display_release();
    native_error=gpud_native_display_result();
    if (released && !native_error) fprintf(stderr,"pie-gpud: Copy refresh after native release result=%d\n",released);
    if (!native_error && backend==&gpud_rkvop_display_ops) gpud_rkvop_retired();
    if (!native_error && backend==&gpud_sunxide_display_ops) gpud_sunxide_retired();
    return native_error;
}
int gpud_display_close(void)
{
    if (native_active && backend==&gpud_rkvop_display_ops && gpud_rkvop_defer_close()) return -EINPROGRESS;
    return close_display(0);
}
int gpud_display_release_terminal(void) { return backend!=&gpud_copy_display_ops; }
int gpud_display_stop(void)
{
    int error=backend==&gpud_copy_display_ops?gpud_bootfb_stop():close_display(1);
    backend=0; driven=NULL; return error;
}
int gpud_display_available(void) { return backend && !native_error && !gpud_device_error(GPUD_DEVICE_DISPLAY); }
unsigned long long gpud_display_capabilities(void)
{
    if (!backend || native_error || gpud_device_error(GPUD_DEVICE_DISPLAY)) return 0;
    if (backend == &gpud_copy_display_ops) return gpud_bootfb_capabilities();
    if (backend == &gpud_rkvop_display_ops) return gpud_rkvop_capabilities();
    return GPUD_DISPLAY_CAP_AVAILABLE | GPUD_DISPLAY_CAP_SURFACES | GPUD_DISPLAY_CAP_ATOMIC |
        (backend->vblank && backend->vblank_arm ? GPUD_DISPLAY_CAP_VBLANK : 0) | GPUD_DISPLAY_CAP_TIMELINES |
        GPUD_DISPLAY_CAP_PLANES | GPUD_DISPLAY_CAP_HUD | (driven ? driven->capabilities : 0) |
        (driven && gpud_display_driver()->minor >= GPUD_DRIVER_LAYOUT_MINOR ? GPUD_DISPLAY_CAP_LAYOUTS : 0);
}
int gpud_display_recovery_ready(void)
{
    return backend && (backend==&gpud_copy_display_ops || native_recovery);
}
int gpud_display_prepare(void)
{
    if (native_error) return native_error;
    if (gpud_device_error(GPUD_DEVICE_DISPLAY)) return -EIO;
    if (!backend) return -ENODEV;
    if (backend!=&gpud_copy_display_ops && !native_active) {
        int error=gpud_connect();
        if (!error) {
            error=backend==&gpud_rkvop_display_ops?gpud_rkvop_start():
                backend==&gpud_sunxide_display_ops?gpud_sunxide_start():driven?driver_result(GPUD_AS(gpud_display_owner(), driven->start())):-ENODEV;
            if (error) gpud_native_display_shown(0);
        }
        if (error) {
            gpud_native_display_release(); native_error=error<0?error:-EIO; return native_error;
        }
        native_active=1;
    }
    return 0;
}
int gpud_display_acquire(void)
{
    int error=gpud_display_prepare();
    if (!error) error=backend_result(GPUD_AS(display_owner(), backend->acquire(gpud_display_unrecovered()?GPUD_DISPLAY_ACQUIRE_UNRECOVERED:0)));
    if (!error && driven) error=gpud_set_graphics(1);
    if (error && console_deferred && driven_console()) {
        unsigned int count;
        if (!gpud_display_console_status(&count) && backend==&gpud_copy_display_ops) error=GPUD_AS(display_owner(), backend->acquire(0));
    }
    if (!error) console_deferred=0;
    return error;
}
static int backend_error(void)
{
    if (native_error) return native_error;
    int error=gpud_device_error(GPUD_DEVICE_DISPLAY);
    if (error) return error;
    return backend && !native_active && backend!=&gpud_copy_display_ops?-ENODEV:0;
}
int gpud_display_prepared(void) { return backend && !backend_error(); }
void gpud_display_owned(void)
{
    if (!backend || backend_error() || !backend->owned) return;
    gpud_console_present(1);
    GPUD_AS_VOID(display_owner(), backend->owned());
    gpud_console_present(0);
    if (driven && gpud_set_graphics(1))
        fprintf(stderr,"pie-gpud: the text console did not enter graphics mode after a mode set; it may receive keys typed on the desktop\n");
}
int gpud_display_outputs(unsigned int index, struct gpud_display_output *out, unsigned int *count, unsigned long long *gen)
{
    memset(out, 0, sizeof(*out)); *count = 0; *gen = 1;
    if (backend_error()) return backend_error();
    return backend ? backend_result(GPUD_AS(display_owner(), backend->outputs(index, out, count, gen))) : index ? -ENOENT : 0;
}
unsigned long long gpud_display_generation(void) { return backend ? GPUD_AS(display_owner(), backend->generation()) : 1; }
int gpud_display_planes(unsigned int first, struct gpud_display_plane *p, unsigned int *n)
{ *n = 0; if (backend_error()) return backend_error(); return backend ? backend_result(GPUD_AS(display_owner(), backend->planes(first, p, n))) : 0; }
struct prepared_state {
    const struct gpud_display_ops *ops;
    void *prepared;
    struct gpud_hud_stage *stage;
    struct gpud_display_hud hud;
    int result, validated;
};
static int offer_hud(const struct gpud_display_state *s,struct prepared_state *p)
{
    int error=gpud_hud_stage_create(s->output_id,s->mode.hdisplay,s->mode.vdisplay,&p->stage);
    for (unsigned int i=0;!error && i<2;i++) error=gpud_hud_stage_buffer(p->stage,i,&p->hud.ports[i],&p->hud.width,&p->hud.height);
    if (!error) { p->hud.front=gpud_hud_stage_front(p->stage); return 0; }
    gpud_hud_stage_finish(p->stage,GPUD_HUD_STAGE_DROP); p->stage=NULL;
    return error;
}
void gpud_display_discard_state(void *handle)
{
    struct prepared_state *p=handle;
    if (!p) return;
    if (backend==p->ops && backend->discard && p->prepared) GPUD_AS_VOID(display_owner(), backend->discard(p->prepared));
    gpud_hud_stage_finish(p->stage,p->validated?GPUD_HUD_STAGE_SPARE:GPUD_HUD_STAGE_DROP);
    free(p);
}
int gpud_display_validate_state(const struct gpud_display_state *s,void **prepared)
{
    *prepared=NULL;
    if (backend_error()) return backend_error();
    if (!backend) return -ENODEV;
    struct prepared_state *p=calloc(1,sizeof(*p));
    if (!p) return -ENOMEM;
    p->ops=backend;
    struct gpud_display_state state=*s;
    int offer_error=driven && s->enabled && (s->flags&GPUD_DISPLAY_ALLOW_MODESET)?offer_hud(s,p):0;
    state.hud=p->stage?&p->hud:NULL;
    int result=backend_result(GPUD_AS(display_owner(), backend->check(&state,&p->prepared)));
    if (result==GPUD_DISPLAY_HUD_NONE && offer_error) result=offer_error;
    else if (result==GPUD_DISPLAY_HUD_SHOWN && !p->stage) result=-EINVAL;
    else if (result>GPUD_DISPLAY_HUD_NONE) result=-EINVAL;
    if (result<0) { gpud_display_discard_state(p); return result; }
    p->result=result; p->validated=result==GPUD_DISPLAY_HUD_SHOWN; *prepared=p; return 0;
}
int gpud_display_submit_state(const struct gpud_display_state *s,void *handle)
{
    struct prepared_state *p=handle;
    if (backend_error()) return backend_error();
    if (!backend) return -ENODEV;
    if (!p || p->ops!=backend) return -ESTALE;
    struct gpud_display_state state=*s;
    state.hud=p->stage?&p->hud:NULL;
    int error=backend_result(GPUD_AS(display_owner(), backend->commit(&state,p->prepared)));
    if (error) return error;
    if (p->result==GPUD_DISPLAY_HUD_NONE) gpud_hud_off(s->output_id);
    if (p->result) {
        gpud_hud_stage_finish(p->stage,p->result==GPUD_DISPLAY_HUD_SHOWN?GPUD_HUD_STAGE_ACCEPT:GPUD_HUD_STAGE_DROP);
        p->stage=NULL;
    }
    gpud_hud_submitted(s->output_id,p->result || !s->enabled);
    return 0;
}
int gpud_display_hud_swap(unsigned int id, unsigned int index)
{ if (backend_error()) return backend_error(); return backend ? backend_result(GPUD_AS(display_owner(), backend->hud_swap(id, index))) : -ENODEV; }
unsigned long long gpud_display_deadline(void) { return ~0ULL; }
int gpud_display_poll(struct gpud_display_update *u)
{
    memset(u, 0, sizeof(*u));
    if (native_error) return native_error;
    if (!backend || (!native_active && backend!=&gpud_copy_display_ops)) return 0;
    int result=backend_result(GPUD_AS(display_owner(), backend->poll(u)));
    u->result=backend_result(u->result);
    if (driven && result>0 && u->kind==GPUD_DISPLAY_PRESENTED) gpud_retire_buffers();
    return result;
}
static int console_failed(int error)
{
    if (gpud_display_unrecovered()) { gpud_console_quiesce(); return 0; }
    fprintf(stderr,"pie-gpud: display console setup result=%d after the service started; using console copying\n",error);
    stop_driven(driven);
    native_active=0; backend=NULL; driven=NULL;
    error=gpud_native_display_release();
    if (!error) error=gpud_bootfb_start();
    if (!error) backend=&gpud_copy_display_ops;
    else fprintf(stderr,"pie-gpud: console copying after a failed console result=%d; display unavailable\n",error);
    return error;
}
int gpud_display_console_status(unsigned int *count)
{
    *count=0;
    if (!native_active || !driven_console() || (gpud_display_unrecovered() && !console_deferred)) return 0;
    int error=driver_result(gpud_console_check(count));
    if (error==GPUD_DRIVER_CONSOLE_PENDING) return 0;
    if (console_deferred) {
        console_deferred=0;
        if (error && !gpud_console_memory_short(error)) return console_failed(error);
    }
    return gpud_display_unrecovered()?0:error;
}

void gpud_display_evict(unsigned int identity) { if (backend && backend->evict) GPUD_AS_VOID(display_owner(), backend->evict(identity)); }
int gpud_display_retired(unsigned long long token) { return backend && backend->retired ? GPUD_AS(display_owner(), backend->retired(token)) : 1; }
void gpud_display_backend_stats(struct gpud_display_stats *out)
{
    if (backend && backend->stats && !backend_error()) GPUD_AS_VOID(display_owner(), backend->stats(out));
    out->console_unavailable=driven_console() && native_active && gpud_console_waiting();
    out->console_short=driven_console()?gpud_console_short_count():0;
}

int gpud_display_vblank(unsigned int id,unsigned long long *sequence,unsigned long long *timestamp,unsigned long long *refresh)
{ if (backend_error()) return backend_error(); return backend && backend->vblank ? backend_result(GPUD_AS(display_owner(), backend->vblank(id,sequence,timestamp,refresh))) : -ENOTSUP; }
int gpud_display_vblank_arm(unsigned int id,unsigned long long target,unsigned int source)
{ if (backend_error()) return backend_error(); return backend && backend->vblank_arm ? backend_result(GPUD_AS(display_owner(), backend->vblank_arm(id,target,source))) : 0; }
