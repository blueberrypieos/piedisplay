/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gpud.h"
static pthread_mutex_t counts_lock=PTHREAD_MUTEX_INITIALIZER;
static unsigned long long calls[3],verified[3],skipped,failed,queries;
static unsigned long long completed_cycles,holds[2];
static unsigned int final_state=2;
static int configured,stay_powered,summarized,cycle_open;
int gpud_v3d_stay_powered(void) { return stay_powered; }
void gpud_v3d_power_result(unsigned int operation,int called,int status,unsigned int state)
{
    pthread_mutex_lock(&counts_lock);
    queries++;
    if (operation<3) {
        if (called) { calls[operation]++; if (!status) verified[operation]++; }
        else skipped++;
    }
    if (status) failed++;
    if (operation==4 && !status) holds[called?1:0]++;
    if (operation<3 && called && !status) {
        if (operation==0 && state==1) cycle_open=1;
        if (operation==1 && state==0 && cycle_open) { completed_cycles++; cycle_open=0; }
    }
    final_state=status?2:state;
    pthread_mutex_unlock(&counts_lock);
}
void gpud_v3d_power_summary(void)
{
    pthread_mutex_lock(&counts_lock);
    if (!summarized) {
        summarized=1;
        fprintf(stderr,"pie-gpud: V3D power summary stay_powered=%d total_calls=%llu called_on=%llu called_off=%llu called_reset=%llu verified_on=%llu verified_off=%llu verified_reset=%llu skipped=%llu failed=%llu state_queries=%llu holds_paused=%llu holds_resumed=%llu final_state=%u completed_cycles=%llu cycle_open=%d\n",
            stay_powered,calls[0]+calls[1]+calls[2],calls[0],calls[1],calls[2],verified[0],verified[1],verified[2],skipped,failed,queries,
            holds[0],holds[1],final_state,completed_cycles,cycle_open);
        fflush(stderr);
    }
    pthread_mutex_unlock(&counts_lock);
}
int gpud_v3d_power_configure(unsigned int soc)
{
    if (configured) return 0;
    const char *value=getenv("GPUD_V3D_STAY_POWERED");
    if (value && strcmp(value,"0") && strcmp(value,"1")) {
        fprintf(stderr,"pie-gpud: GPUD_V3D_STAY_POWERED=%s expected unset|0|1\n",value);
        return -1;
    }
    int result=atexit(gpud_v3d_power_summary);
    if (result) {
        fprintf(stderr,"pie-gpud: V3D summary registration result=%d expected=0\n",result);
        return -1;
    }
    stay_powered=value ? !strcmp(value,"1") : soc==2712;
    configured=1;
    fprintf(stderr,"pie-gpud: V3D power policy soc=%u stay_powered=%d override=%s\n",soc,stay_powered,value?value:"unset");
    return 0;
}
