/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#include <grp.h>
#include <pthread.h>
#include <pwd.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include "gpud_access.h"
#define VIDEO_CACHE_NS 1000000000ULL
#define VIDEO_CACHE_ENTRIES 8U
static pthread_mutex_t video_lock=PTHREAD_MUTEX_INITIALIZER;
static struct { uint32_t uid, gid; int member; uint64_t checked; } video_cache[VIDEO_CACHE_ENTRIES];
static unsigned int video_next;
static uint64_t video_clock(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC,&now)) return 0;
    return (uint64_t)now.tv_sec*1000000000ULL+(uint64_t)now.tv_nsec;
}
static int video_member(const audit_token_t *audit)
{
    struct group *video=getgrnam("video");
    if (!video) return -1;
    gid_t gid=video->gr_gid;
    if (audit->val[2]==gid) return 1;
    struct passwd *user=getpwuid((uid_t)audit->val[1]);
    if (!user) return -1;
    int capacity=16;
    for (unsigned int attempt=0;attempt<2;attempt++) {
        int *groups=calloc((size_t)capacity,sizeof(*groups));
        if (!groups) return -1;
        int count=capacity;
        int error=getgrouplist(user->pw_name,(int)audit->val[2],groups,&count);
        if (error>=0 && count>=0 && count<=capacity) {
            int member=0;
            for (int i=0;i<count;i++) if ((gid_t)groups[i]==gid) member=1;
            free(groups);
            return member;
        }
        free(groups);
        if (count<=capacity || count>65536) return -1;
        capacity=count;
    }
    return -1;
}
int gpud_video_authorized(const audit_token_t *audit)
{
    if (!audit) return 0;
    if (!audit->val[1]) return 1;
    pthread_mutex_lock(&video_lock);
    uint64_t now=video_clock();
    for (unsigned int i=0;now && i<VIDEO_CACHE_ENTRIES;i++)
        if (video_cache[i].checked && video_cache[i].uid==audit->val[1] && video_cache[i].gid==audit->val[2] &&
            now-video_cache[i].checked<VIDEO_CACHE_NS) {
            int member=video_cache[i].member;
            pthread_mutex_unlock(&video_lock);
            return member;
        }
    int member=video_member(audit);
    if (member>=0 && now) {
        unsigned int slot=video_next++%VIDEO_CACHE_ENTRIES;
        for (unsigned int i=0;i<VIDEO_CACHE_ENTRIES;i++)
            if (video_cache[i].uid==audit->val[1] && video_cache[i].gid==audit->val[2]) slot=i;
        video_cache[slot].uid=audit->val[1]; video_cache[slot].gid=audit->val[2];
        video_cache[slot].member=member; video_cache[slot].checked=now;
    }
    pthread_mutex_unlock(&video_lock);
    return member>0;
}
