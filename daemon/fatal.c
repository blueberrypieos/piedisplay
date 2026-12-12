/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/ucontext.h>
#include <mach-o/dyld.h>
#include <mach/arm/thread_status.h>
#include "gpud_fatal.h"
_Static_assert(ATOMIC_LONG_LOCK_FREE==2,"fatal addresses require lock-free loads");
static _Atomic uintptr_t image_load,image_slide;
static struct { _Atomic uintptr_t base; char path[GPUD_FATAL_PATH_SIZE]; } images[GPUD_FATAL_IMAGES];
static volatile sig_atomic_t probe_read=-1,probe_write=-1;
static atomic_flag reporting=ATOMIC_FLAG_INIT;
struct record { char bytes[4096]; size_t used; };
static void literal(struct record *r,const char *s)
{
    while (*s && r->used<sizeof(r->bytes)) r->bytes[r->used++]=*s++;
}
static void number(struct record *r,uintptr_t value,unsigned int base)
{
    char digits[32]; unsigned int count=0;
    do { digits[count++]="0123456789abcdef"[value%base]; value/=base; } while (value);
    while (count && r->used<sizeof(r->bytes)) r->bytes[r->used++]=digits[--count];
}
static void field(struct record *r,const char *name,uintptr_t value)
{
    literal(r,name); literal(r,"0x"); number(r,value,16);
}
static void emit(struct record *r)
{
    size_t done=0; unsigned int interrupted=0;
    while (done<r->used) {
        ssize_t n=write(STDERR_FILENO,r->bytes+done,r->used-done);
        if (n>0) done+=(size_t)n;
        else if (n<0 && errno==EINTR && interrupted++<4) continue;
        else break;
    }
    r->used=0;
}
static int frame_read(uintptr_t address,uintptr_t frame[2])
{
    ssize_t n;
    unsigned int interrupted=0;
    do { n=write(probe_write,(const void *)address,2*sizeof(*frame)); }
    while (n<0 && errno==EINTR && interrupted++<4);
    if (n!=(ssize_t)(2*sizeof(*frame))) return 0;
    interrupted=0;
    do { n=read(probe_read,frame,2*sizeof(*frame)); }
    while (n<0 && errno==EINTR && interrupted++<4);
    return n==(ssize_t)(2*sizeof(*frame));
}
static void registers(const ucontext_t *uc,uintptr_t *pc,uintptr_t *lr,uintptr_t *sp,uintptr_t *fp)
{
    if (!uc || !uc->uc_mcontext) return;
    *pc=arm_thread_state64_get_pc(uc->uc_mcontext->__ss);
    *lr=arm_thread_state64_get_lr(uc->uc_mcontext->__ss);
    *sp=arm_thread_state64_get_sp(uc->uc_mcontext->__ss);
    *fp=arm_thread_state64_get_fp(uc->uc_mcontext->__ss);
}
static void fatal_signal(int signal_number,siginfo_t *info,void *context)
{
    struct record r={.used=0};
    uintptr_t pc=0,lr=0,sp=0,fp=0;
    registers(context,&pc,&lr,&sp,&fp);
    literal(&r,"pie-gpud: fatal signal="); number(&r,(unsigned int)signal_number,10);
    literal(&r," si_code=");
    int code=info?info->si_code:0;
    if (code<0) { literal(&r,"-"); number(&r,0U-(unsigned int)code,10); }
    else number(&r,(unsigned int)code,10);
    field(&r," address=",info?(uintptr_t)info->si_addr:0);
    field(&r," thread=",(uintptr_t)pthread_self());
    field(&r," pc=",pc); field(&r," lr=",lr); field(&r," sp=",sp); field(&r," fp=",fp);
    field(&r," load=",atomic_load_explicit(&image_load,memory_order_relaxed));
    field(&r," slide=",atomic_load_explicit(&image_slide,memory_order_relaxed));
    literal(&r,"\n"); emit(&r);
    for (unsigned int i=0;i<GPUD_FATAL_IMAGES;i++) {
        uintptr_t base=atomic_load_explicit(&images[i].base,memory_order_acquire);
        if (!base) continue;
        literal(&r,"pie-gpud: fatal image="); literal(&r,images[i].path);
        field(&r," load=",base); literal(&r,"\n"); emit(&r);
    }
    if (!atomic_flag_test_and_set_explicit(&reporting,memory_order_relaxed)) {
        unsigned int count=0;
        const char *stop="limit";
        for (;count<48;count++) {
            uintptr_t frame[2];
            if (!fp) { stop="end"; break; }
            if ((fp&15) || fp<sp || fp-sp>8U*1024U*1024U) { stop="bounds"; break; }
            if (!frame_read(fp,frame)) { stop="unreadable"; break; }
            literal(&r,"pie-gpud: fatal frame="); number(&r,count,10);
            field(&r," fp=",fp); field(&r," ra=",frame[1]); literal(&r,"\n");
            if (frame[0]<=fp) { stop="nonincreasing"; count++; break; }
            fp=frame[0];
        }
        literal(&r,"pie-gpud: fatal walk_frames="); number(&r,count,10);
        literal(&r," walk_stop="); literal(&r,stop); literal(&r,"\n"); emit(&r);
    }
    struct sigaction reset={0};
    reset.sa_handler=SIG_DFL;
    sigemptyset(&reset.sa_mask);
    if (sigaction(signal_number,&reset,NULL)) _exit(128+signal_number);
    sigset_t unblocked;
    sigemptyset(&unblocked); sigaddset(&unblocked,signal_number);
    sigprocmask(SIG_UNBLOCK,&unblocked,NULL);
    kill(getpid(),signal_number);
    _exit(128+signal_number);
}
static void image_record(void)
{
    atomic_store(&image_load,(uintptr_t)_dyld_get_image_header(0));
    atomic_store(&image_slide,(uintptr_t)_dyld_get_image_vmaddr_slide(0));
}
void gpud_fatal_image(unsigned int slot,const char *path,const void *base)
{
    if (slot>=GPUD_FATAL_IMAGES) return;
    atomic_store_explicit(&images[slot].base,0,memory_order_release);
    if (!base || !path) return;
    size_t i=0;
    for (;path[i] && i+1<sizeof(images[slot].path);i++) images[slot].path[i]=path[i];
    images[slot].path[i]=0;
    atomic_store_explicit(&images[slot].base,(uintptr_t)base,memory_order_release);
}
int gpud_fatal_install(void)
{
    int descriptors[2];
    if (pipe(descriptors)) return -1;
    for (unsigned int i=0;i<2;i++) {
        if (fcntl(descriptors[i],F_SETFL,O_NONBLOCK)<0 || fcntl(descriptors[i],F_SETFD,FD_CLOEXEC)<0) {
            int error=errno; close(descriptors[0]); close(descriptors[1]); errno=error; return -1;
        }
    }
    probe_read=descriptors[0]; probe_write=descriptors[1];
    image_record();
    struct sigaction action={0};
    action.sa_sigaction=fatal_signal;
    action.sa_flags=SA_SIGINFO|SA_RESETHAND;
    sigfillset(&action.sa_mask);
    const int signals[]={SIGSEGV,SIGBUS,SIGILL,SIGABRT};
    for (unsigned int i=0;i<sizeof(signals)/sizeof(signals[0]);i++)
        if (sigaction(signals[i],&action,NULL)) return -1;
    return 0;
}
