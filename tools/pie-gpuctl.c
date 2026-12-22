/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include <libproc.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../client/display_ipc.h"
#include "pie/gpud_gpu.h"
#include "gpud_settings.h"
static const char usage[]="usage: pie-gpuctl planes|stats|hud [on|off|status]\n"
    "       pie-gpuctl authorize PID\n"
    "       pie-gpuctl gpu clock [auto|MHZ]\n"
    "       pie-gpuctl gpu memory [total|program|buffer [auto|SIZE]]\n"
    "       pie-gpuctl display mode [OUTPUT] [WxH@HZ|auto]\n"
    "       Root can authorize a display owner. PID 0 clears authorization.\n"
    "       Root can set the GPU clock, the GPU memory limits and the display mode\n"
    "       of each output. They are kept across restarts. SIZE is a number with M\n"
    "       or G, such as 256M or 2G. total is shared by all programs, program is\n"
    "       the most one program may use and buffer the largest single buffer. auto\n"
    "       removes the saved value. OUTPUT may be left out when one output is\n"
    "       connected. A new display mode restarts the login session when one is\n"
    "       running.\n";
static const char *result_text(int result)
{
    switch (result) {
    case 1: return "permission denied: run as root";
    case 13: return "permission denied";
    case 16: return "busy";
    case 19: return "no device";
    case 22: return "not offered by this device";
    case 45: case 95: return "not supported by this pie-gpud or GPU driver";
    default: return result<0?"no reply from pie-gpud":"failed";
    }
}
static int gpu_call(struct gpud_gpu_call *call,struct gpud_gpu_result_data *out)
{
    static union {
        struct gpud_gpu_request request;
        struct { struct gpud_gpu_reply reply; mach_msg_max_trailer_t trailer; } answer;
    } m;
    mach_port_t service=MACH_PORT_NULL,reply=MACH_PORT_NULL;
    if (bootstrap_look_up(bootstrap_port,GPUD_GPU_SERVICE,&service)) return -EIO;
    if (mach_port_allocate(mach_task_self(),MACH_PORT_RIGHT_RECEIVE,&reply)) {
        mach_port_deallocate(mach_task_self(),service); return -EIO;
    }
    memset(&m,0,sizeof(m));
    m.request.header=(mach_msg_header_t){.msgh_bits=MACH_MSGH_BITS_COMPLEX|MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,MACH_MSG_TYPE_MAKE_SEND_ONCE),
        .msgh_size=sizeof(m.request),.msgh_remote_port=service,.msgh_local_port=reply,.msgh_id=GPUD_GPU_REQUEST_ID};
    m.request.body.msgh_descriptor_count=GPUD_GPU_PORTS;
    for (unsigned int i=0;i<GPUD_GPU_PORTS;i++)
        m.request.ports[i]=(mach_msg_port_descriptor_t){.disposition=MACH_MSG_TYPE_COPY_SEND,.type=MACH_MSG_PORT_DESCRIPTOR};
    m.request.version=GPUD_GPU_VERSION;
    m.request.call=*call;
    m.request.call.request_id=1;
    kern_return_t error=mach_msg(&m.request.header,MACH_SEND_MSG|MACH_SEND_TIMEOUT|MACH_RCV_MSG|MACH_RCV_TIMEOUT,
        sizeof(m.request),sizeof(m),reply,10000,MACH_PORT_NULL);
    mach_port_mod_refs(mach_task_self(),reply,MACH_PORT_RIGHT_RECEIVE,-1);
    mach_port_deallocate(mach_task_self(),service);
    if (error) return -EIO;
    struct gpud_gpu_reply *r=&m.answer.reply;
    int valid=!(r->header.msgh_bits&MACH_MSGH_BITS_COMPLEX) && r->header.msgh_id==GPUD_GPU_REPLY_ID &&
        r->header.msgh_size==sizeof(*r) && r->version==GPUD_GPU_VERSION && r->opcode==call->opcode && r->data.request_id==1;
    if (valid) *out=r->data;
    mach_msg_destroy(&r->header);
    return valid?(int)out->result:-EIO;
}
static void print_mhz(const char *prefix,unsigned long long hz)
{
    unsigned long long khz=(hz+500)/1000;
    if (khz%1000) printf("%s%llu.%03llu",prefix,khz/1000,khz%1000);
    else printf("%s%llu",prefix,khz/1000);
}
static int gpu_clock(const char *value)
{
    struct gpud_gpu_call call={.opcode=GPUD_GPU_GET_CLOCK};
    struct gpud_gpu_result_data reply;
    int error=gpu_call(&call,&reply);
    if (error) { fprintf(stderr,"pie-gpuctl: GPU clock: %s (result=%d)\n",result_text(error),error); return 1; }
    struct gpud_gpu_clock clock=reply.args.clock;
    if (clock.preset_count>GPUD_GPU_MAX_CLOCK_PRESETS) { fputs("pie-gpuctl: GPU clock: malformed reply\n",stderr); return 1; }
    if (!value) {
        if (clock.saved_hz) { print_mhz("gpu clock: ",clock.saved_hz); printf(" MHz\n"); }
        else printf("gpu clock: auto\n");
        print_mhz("rate: ",clock.rate_hz); printf(" MHz\n");
        printf("choices: auto");
        for (unsigned int i=0;i<clock.preset_count;i++) print_mhz(" ",clock.presets[i]);
        printf(" (MHz)\n");
        return 0;
    }
    unsigned long long hz=0;
    if (strcmp(value,"auto")) {
        unsigned long long mhz;
        const char *end=gpud_settings_number(value,100000,&mhz);
        if (!end || *end) { fputs(usage,stderr); return 64; }
        for (unsigned int i=0;i<clock.preset_count;i++) if ((clock.presets[i]+500000)/1000000==mhz) hz=clock.presets[i];
        if (!hz) { fprintf(stderr,"pie-gpuctl: GPU clock %s MHz: not offered by this device\n",value); return 1; }
    }
    call=(struct gpud_gpu_call){.opcode=GPUD_GPU_SET_CLOCK,.args.clock.saved_hz=hz};
    for (unsigned int attempt=0;;attempt++) {
        error=gpu_call(&call,&reply);
        if (error!=GPUD_GPU_BUSY || attempt>=100) break;
        usleep(50000);
    }
    if (error) { fprintf(stderr,"pie-gpuctl: GPU clock %s: %s (result=%d)\n",value,result_text(error),error); return 1; }
    return gpu_clock(NULL);
}
static const char *size_text(char *text,size_t size,unsigned long long bytes)
{
    unsigned long long mib=bytes>>20;
    if (mib && !(mib%1024)) snprintf(text,size,"%lluG",mib/1024);
    else snprintf(text,size,"%lluM",mib);
    return text;
}
static void memory_print(const struct gpud_gpu_memory_state *m,int v3d)
{
    char a[24],b[24],c[24];
    printf("%-10s%-10s%-10s%s\n","limit","saved","in force","allowed");
    for (unsigned int i=0;i<GPUD_GPU_MEMORY_ITEMS;i++) {
        const struct gpud_gpu_memory_value *v=&m->values[i];
        printf("%-10s%-10s%-10s",gpud_settings_memory_name(i),v->saved_bytes?size_text(a,sizeof(a),v->saved_bytes):"auto",
            size_text(b,sizeof(b),v->active_bytes));
        printf("%s to %s\n",size_text(a,sizeof(a),v->minimum_bytes),size_text(c,sizeof(c),v->maximum_bytes));
    }
    printf("in use: %s by all programs, %s of the total kept for the display\n",
        size_text(a,sizeof(a),m->used_bytes+(1ULL<<20)-1),size_text(b,sizeof(b),m->reserve_bytes));
    for (unsigned int i=0;i<GPUD_GPU_MEMORY_ITEMS;i++) {
        const struct gpud_gpu_memory_value *v=&m->values[i];
        if (v->flags&GPUD_GPU_MEMORY_REFUSED)
            printf("%s: the saved %s is not possible on this device, auto is used\n",
                gpud_settings_memory_name(i),size_text(a,sizeof(a),v->saved_bytes));
    }
    unsigned long long vulkan=v3d?129:128;
    if (m->values[GPUD_GPU_MEMORY_BUFFER].active_bytes>>20<vulkan)
        printf("warning: Vulkan programs may expect buffers of %lluM on this GPU\n",vulkan);
}
static int memory_refused(const char *name,const char *value,const struct gpud_gpu_memory_set *set)
{
    char limit[24];
    size_text(limit,sizeof(limit),set->limit_bytes);
    fprintf(stderr,"pie-gpuctl: GPU memory %s %s: ",name,value);
    switch (set->reason) {
    case GPUD_GPU_MEMORY_TOO_SMALL: fprintf(stderr,"too small, the least is %s",limit); break;
    case GPUD_GPU_MEMORY_ABOVE_DEVICE: fprintf(stderr,"too large, this device allows at most %s",limit); break;
    case GPUD_GPU_MEMORY_ABOVE_TOTAL: fprintf(stderr,"too large, the total leaves at most %s; raise the total first",limit); break;
    case GPUD_GPU_MEMORY_ABOVE_PROGRAM: fprintf(stderr,"too large, one program may use %s; raise the program limit first",limit); break;
    case GPUD_GPU_MEMORY_BELOW_PROGRAM: fprintf(stderr,"too small for the saved program limit of %s; lower that first or set it to auto",limit); break;
    case GPUD_GPU_MEMORY_BELOW_BUFFER: fprintf(stderr,"too small for the saved buffer limit of %s; lower that first or set it to auto",limit); break;
    case GPUD_GPU_MEMORY_DRIVER_REFUSED: fputs("the GPU driver refused the new total",stderr); break;
    default: fputs("refused",stderr); break;
    }
    fputs("\nNothing was saved.\n",stderr);
    return 1;
}
static int gpu_memory(const char *name,const char *value)
{
    unsigned int item=0;
    unsigned long long bytes=0;
    if (name) {
        while (item<GPUD_GPU_MEMORY_ITEMS && strcmp(name,gpud_settings_memory_name(item))) item++;
        if (item==GPUD_GPU_MEMORY_ITEMS || (value && strcmp(value,"auto") && gpud_settings_size(value,&bytes))) { fputs(usage,stderr); return 64; }
    }
    struct gpud_gpu_call call={.opcode=value?GPUD_GPU_SET_MEMORY:GPUD_GPU_GET_MEMORY};
    if (value) call.args.memory_set=(struct gpud_gpu_memory_set){.item=item,.bytes=bytes};
    struct gpud_gpu_result_data reply;
    int error=gpu_call(&call,&reply);
    if ((error==GPUD_GPU_INVALID || error==GPUD_GPU_IO) && value && reply.args.memory_set.reason)
        return memory_refused(name,value,&reply.args.memory_set);
    if (error) {
        fprintf(stderr,"pie-gpuctl: GPU memory%s%s%s%s: %s (result=%d)\n",name?" ":"",name?name:"",value?" ":"",value?value:"",result_text(error),error);
        return 1;
    }
    const struct gpud_gpu_memory_state *m=&reply.args.memory;
    if (m->version!=GPUD_GPU_MEMORY_VERSION || m->size<sizeof(*m)) { fputs("pie-gpuctl: GPU memory: malformed reply\n",stderr); return 1; }
    memory_print(m,(reply.capabilities&GPUD_GPU_CAP_V3D)!=0);
    if (!value) return 0;
    puts("In force now. Start running programs again to see the new limits.");
    if (m->used_bytes+m->reserve_bytes>m->values[GPUD_GPU_MEMORY_TOTAL].active_bytes)
        puts("Programs hold more than the new total. They get no more GPU memory until enough is released.");
    return 0;
}
static int mode_get(struct display_client *c,unsigned int index,struct gpud_display_setting_reply *out)
{
    struct gpud_display_request r; static union display_reply reply;
    display_request(&r,GPUD_DISPLAY_MODE_GET);
    r.data.mode.index=index;
    c->generation=0;
    int error=display_call(c,&r,&reply);
    if (!error) { *out=reply.setting; out->output.name[sizeof(out->output.name)-1]=0; }
    return error;
}
static int preferred_index(const struct gpud_display_output *o)
{
    unsigned int count=o->mode_count<GPUD_DISPLAY_MAX_MODES?o->mode_count:GPUD_DISPLAY_MAX_MODES;
    for (unsigned int i=0;i<count;i++) if (o->modes[i].type&GPUD_DISPLAY_MODE_PREFERRED) return (int)i;
    return -1;
}
static int needs_restart(const struct gpud_display_output *o)
{
    struct gpud_display_mode_setting current,preferred;
    int chosen=preferred_index(o);
    if (o->connection!=1 || !o->enabled || chosen<0) return 0;
    gpud_settings_mode_of(&o->current_mode,&current);
    gpud_settings_mode_of(&o->modes[chosen],&preferred);
    return memcmp(&current,&preferred,sizeof(current))!=0;
}
static void display_print(const struct gpud_display_setting_reply *s)
{
    const struct gpud_display_output *o=&s->output;
    char text[48];
    struct gpud_display_mode_setting mode;
    gpud_settings_mode_format(&s->saved,text,sizeof(text));
    printf("output: %s\ndisplay mode: %s\n",o->name,text);
    if (o->connection!=1) { printf("connected: no\n"); return; }
    gpud_settings_mode_of(&o->current_mode,&mode);
    gpud_settings_mode_format(&mode,text,sizeof(text));
    printf("active: %s\n",o->enabled && mode.width?text:"none");
    int chosen=preferred_index(o);
    if (chosen>=0) gpud_settings_mode_of(&o->modes[chosen],&mode);
    gpud_settings_mode_format(&mode,text,sizeof(text));
    printf("next start: %s\nchoices: auto",chosen>=0?text:"unknown");
    unsigned int count=o->mode_count<GPUD_DISPLAY_MAX_MODES?o->mode_count:GPUD_DISPLAY_MAX_MODES;
    for (unsigned int i=0;i<count;i++) {
        gpud_settings_mode_of(&o->modes[i],&mode);
        int seen=0;
        for (unsigned int j=0;j<i && !seen;j++) {
            struct gpud_display_mode_setting other;
            gpud_settings_mode_of(&o->modes[j],&other);
            seen=!memcmp(&mode,&other,sizeof(mode));
        }
        if (seen || !mode.width) continue;
        gpud_settings_mode_format(&mode,text,sizeof(text));
        printf(" %s",text);
    }
    printf("\n");
}
static int restart_session(void)
{
    static const char manager[]="/usr/libexec/pie-login";
    int count=proc_listallpids(NULL,0);
    if (count<0) return -1;
    if (!count) return 0;
    pid_t *pids=calloc((size_t)count+64,sizeof(*pids));
    if (!pids) return -1;
    count=proc_listallpids(pids,(int)(((size_t)count+64)*sizeof(*pids)));
    if (count<0) { free(pids); return -1; }
    int signalled=0,failed=0;
    for (int i=0;i<count;i++) {
        char path[PROC_PIDPATHINFO_MAXSIZE];
        struct proc_bsdinfo info;
        if (pids[i]<=1 || proc_pidpath(pids[i],path,sizeof(path))<=0 || strcmp(path,manager) ||
            proc_pidinfo(pids[i],PROC_PIDTBSDINFO,0,&info,sizeof(info))!=(int)sizeof(info) || info.pbi_ppid!=1) continue;
        if (!kill(pids[i],SIGTERM)) signalled=1;
        else if (errno!=ESRCH) failed=1;
    }
    free(pids);
    return failed?-1:signalled?1:0;
}
static int display_mode(const char *first,const char *second)
{
    struct gpud_display_mode_setting setting={0};
    const char *output=NULL,*value=NULL;
    if (second) { output=first; value=second; }
    else if (first && !gpud_settings_mode_parse(first,&setting)) value=first;
    else output=first;
    if ((value && gpud_settings_mode_parse(value,&setting)) ||
        (output && !gpud_settings_name_valid(output,strlen(output)+1))) { fputs(usage,stderr); return 64; }
    struct display_client c;
    static struct gpud_display_setting_reply s;
    if (display_open(&c)) { fprintf(stderr,"pie-gpuctl: display mode: %s\n",result_text(-EIO)); return 1; }
    unsigned int shown=0,connected=0,count=1;
    char only[sizeof(s.output.name)]={0};
    int error=0,status=0;
    for (unsigned int i=0;i<count;i++) {
        error=mode_get(&c,i,&s);
        if (error==GPUD_DISPLAY_ENOENT && !i) { error=0; break; }
        if (error) break;
        count=s.count<=GPUD_DISPLAY_MAX_OUTPUTS?s.count:GPUD_DISPLAY_MAX_OUTPUTS;
        if (s.output.connection==1) { connected++; memcpy(only,s.output.name,sizeof(only)); }
        if (value || (output && strcmp(output,s.output.name))) continue;
        if (shown++) printf("\n");
        display_print(&s);
    }
    if (error) {
        if (error==GPUD_DISPLAY_ENODEV) fputs("pie-gpuctl: display mode: display is not active\n",stderr);
        else fprintf(stderr,"pie-gpuctl: display mode: %s (result=%d)\n",result_text(error),error);
        display_close(&c); return 1;
    }
    if (!value) {
        if (output && !shown) { fprintf(stderr,"pie-gpuctl: display mode: no output %s\n",output); status=1; }
        else if (!shown) printf("no outputs\n");
        display_close(&c); return status;
    }
    if (!output) {
        if (connected!=1) {
            fprintf(stderr,"pie-gpuctl: display mode %s: name the output\n",value);
            display_close(&c); return 64;
        }
        output=only;
    }
    struct gpud_display_request r; union display_reply reply;
    display_request(&r,GPUD_DISPLAY_MODE_SET);
    memcpy(r.data.mode.output,output,strlen(output));
    r.data.mode.mode=setting;
    error=display_call(&c,&r,&reply);
    if (error) {
        fprintf(stderr,"pie-gpuctl: display mode %s %s: %s (result=%d)\n",output,value,result_text(error),error);
        display_close(&c); return 1;
    }
    int restart=0;
    for (unsigned int i=0;i<count && !error;i++) {
        error=mode_get(&c,i,&s);
        if (!error && !strcmp(s.output.name,output)) { display_print(&s); restart=needs_restart(&s.output); }
    }
    if (error) { fprintf(stderr,"pie-gpuctl: display mode: %s (result=%d)\n",result_text(error),error); status=1; }
    else if (restart) {
        int result=restart_session();
        if (result<0) { fputs("pie-gpuctl: could not restart the login session\n",stderr); status=1; }
        else if (result) puts("restarting the login session");
        else puts("display mode applies at the next session start");
    }
    display_close(&c); return status;
}
int main(int argc,char **argv)
{
    if (argc>=3 && argc<=4 && !strcmp(argv[1],"gpu") && !strcmp(argv[2],"clock")) return gpu_clock(argc==4?argv[3]:NULL);
    if (argc>=3 && argc<=5 && !strcmp(argv[1],"gpu") && !strcmp(argv[2],"memory"))
        return gpu_memory(argc>=4?argv[3]:NULL,argc==5?argv[4]:NULL);
    if (argc>=3 && argc<=5 && !strcmp(argv[1],"display") && !strcmp(argv[2],"mode"))
        return display_mode(argc>=4?argv[3]:NULL,argc==5?argv[4]:NULL);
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
