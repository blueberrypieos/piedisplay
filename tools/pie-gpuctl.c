/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include <stdio.h>
#include <stdlib.h>
#include "../client/display_ipc.h"
int main(int argc,char **argv)
{
    static const char usage[]="usage: pie-gpuctl planes|stats|hud [on|off|status]\n"
        "       pie-gpuctl authorize PID\n"
        "       Root can authorize a display owner. PID 0 clears authorization.\n";
    if (argc<2 || argc>3) { fputs(usage,stderr); return 64; }
    if (!strcmp(argv[1],"authorize")) {
        if (argc!=3 || argv[2][0]<'0' || argv[2][0]>'9') { fputs(usage,stderr); return 64; }
        char *end;
        errno=0;
        long pid=strtol(argv[2],&end,10);
        if (errno || *end || pid>INT32_MAX) { fputs(usage,stderr); return 64; }
        int error=gpud_display_authorize((pid_t)pid);
        if (error) fprintf(stderr,"pie-gpuctl: result=%d\n",error);
        return error?1:0;
    }
    unsigned int op=!strcmp(argv[1],"planes")?GPUD_DISPLAY_GET_RESOURCES:
        !strcmp(argv[1],"stats")?GPUD_DISPLAY_GET_STATS:!strcmp(argv[1],"hud")?GPUD_DISPLAY_HUD_GET:0;
    if (!op || (argc==3 && op!=GPUD_DISPLAY_HUD_GET)) { fputs(usage,stderr); return 64; }
    if (op==GPUD_DISPLAY_HUD_GET && argc==3 && strcmp(argv[2],"status")) {
        if (strcmp(argv[2],"on") && strcmp(argv[2],"off")) { fputs(usage,stderr); return 64; }
        op=GPUD_DISPLAY_HUD_SET;
    }
    struct display_client c; struct gpud_display_request r; union display_reply reply;
    if (display_open(&c)) return 1;
    unsigned int cursor=0; int error=0;
    do {
        display_request(&r,op);
        if (op==GPUD_DISPLAY_GET_RESOURCES) { r.data.resources.first=cursor; r.data.resources.count=GPUD_DISPLAY_MAX_PLANES; }
        if (op==GPUD_DISPLAY_HUD_SET) r.data.hud.enabled=!strcmp(argv[2],"on");
        error=display_call(&c,&r,&reply); if (error) break;
        if (op==GPUD_DISPLAY_GET_RESOURCES) {
            c.generation=reply.base.generation;
            unsigned int count=reply.resources.count;
            if (count>GPUD_DISPLAY_MAX_PLANES || reply.resources.first!=cursor || reply.resources.next!=cursor+count ||
                (!count && cursor<reply.resources.plane_count)) {
                fprintf(stderr,"pie-gpuctl: malformed plane page first=%u count=%u next=%u planes=%u\n",
                    reply.resources.first,count,reply.resources.next,reply.resources.plane_count);
                error=-1; break;
            }
            for (unsigned int i=0;i<count;i++) {
                struct gpud_display_plane *p=&reply.resources.planes[i];
                printf("plane=%u name=%s type=%u zpos=%u reserved=%u outputs=%u formats=%u\n",p->id,p->name,p->type,p->zpos,
                    !!(p->flags&GPUD_DISPLAY_PLANE_RESERVED),p->output_count,p->format_count);
            }
            cursor=reply.resources.next;
        } else if (op==GPUD_DISPLAY_GET_STATS) {
            const struct gpud_display_stats *s=&reply.stats.stats;
            printf("presented=%llu missed_sequences=%llu hud_swaps=%llu hud_failures=%llu hud_deferrals=%llu\n",
                (unsigned long long)s->presented,(unsigned long long)s->missed_sequences,
                (unsigned long long)s->hud_swaps,(unsigned long long)s->hud_failures,(unsigned long long)s->hud_deferrals);
            printf("underflows=%llu missed_windows=%llu spurious_interrupts=%llu retiring=%llu\n",
                (unsigned long long)s->underflows,(unsigned long long)s->missed_windows,
                (unsigned long long)s->spurious_interrupts,(unsigned long long)s->retiring);
            printf("console_unavailable=%llu console_short=%llu\n",
                (unsigned long long)s->console_unavailable,(unsigned long long)s->console_short);
        }
        else printf("HUD enabled=%u visible=%u\n",reply.hud.enabled,reply.hud.visible);
    } while (op==GPUD_DISPLAY_GET_RESOURCES && cursor<reply.resources.plane_count);
    if (error) fprintf(stderr,"pie-gpuctl: result=%d\n",error);
    display_close(&c); return error?1:0;
}
