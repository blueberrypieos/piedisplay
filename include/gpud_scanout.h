/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_SCANOUT_H
#define GPUD_SCANOUT_H
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>
#include <mach/mach.h>
#include <stdint.h>
static inline IOSurfaceRef gpud_surface_create(uint32_t width, uint32_t height, uint32_t format, unsigned int scanout)
{
    int64_t pitch = ((int64_t)width * 4 + 63) & ~63LL;
    int64_t values[] = { width, height, pitch, (pitch * height + 16383) & ~16383LL, 4, format, 3 };
    const CFStringRef keys[] = { kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerRow,
        kIOSurfaceAllocSize, kIOSurfaceBytesPerElement, kIOSurfacePixelFormat, CFSTR("IOSurfaceCacheMode") };
    CFMutableDictionaryRef properties = CFDictionaryCreateMutable(NULL, 0,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!properties) return NULL;
    unsigned int i;
    unsigned int count=sizeof(keys)/sizeof(keys[0])-!!scanout;
    for (i = 0; i < count; i++) {
        CFNumberRef value = CFNumberCreate(NULL, kCFNumberSInt64Type, &values[i]);
        if (!value) break;
        CFDictionarySetValue(properties, keys[i], value);
        CFRelease(value);
    }
    if (scanout) CFDictionarySetValue(properties, CFSTR("IOSurfacePIEScanout"), kCFBooleanTrue);
    IOSurfaceRef surface = i == count ? IOSurfaceCreate(properties) : NULL;
    CFRelease(properties);
    return surface;
}
static inline IOSurfaceRef gpud_scanout_create(uint32_t width,uint32_t height,uint32_t format)
{ return gpud_surface_create(width,height,format,1); }
static inline IOSurfaceRef gpud_copy_create(uint32_t width,uint32_t height,uint32_t format)
{ return gpud_surface_create(width,height,format,0); }
#endif
