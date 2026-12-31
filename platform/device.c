/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#define GPUD_DEVICE_RAW_CALLS
#include "gpud_darwin.h"
#include <stdio.h>
static io_connect_t clients[kPIEGfxCopyClient+1];
static io_connect_t released_display;
void gpud_device_track(io_connect_t client,unsigned int kind)
{
    if (kind==kPIEGfxDisplayClient) __atomic_store_n(&released_display,0,__ATOMIC_RELEASE);
    if (kind>=kPIEGfxDisplayClient && kind<=kPIEGfxCopyClient) __atomic_store_n(&clients[kind],client,__ATOMIC_RELEASE);
}
void gpud_device_untrack(io_connect_t client)
{
    io_connect_t old=client;
    __atomic_compare_exchange_n(&released_display,&old,0,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
    for (unsigned int i=0;i<=kPIEGfxCopyClient;i++) {
        io_connect_t expected=client;
        __atomic_compare_exchange_n(&clients[i],&expected,0,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
    }
}
static unsigned int client_role(io_connect_t client)
{
    if (client) for (unsigned int i=0;i<=kPIEGfxCopyClient;i++)
        if (client==__atomic_load_n(&clients[i],__ATOMIC_ACQUIRE))
            return i==kPIEGfxGPUClient?GPUD_DEVICE_GPU:GPUD_DEVICE_DISPLAY;
    return GPUD_DEVICE_COUNT;
}
static kern_return_t device_result(unsigned int role,uint32_t selector,kern_return_t result)
{
    if (role>=GPUD_DEVICE_COUNT || result!=kIOReturnNotReady || selector==kPIEGfxSetConsoleMode) return result;
    if (!gpud_device_error(role))
        fprintf(stderr,"pie-gpud: %s device answered NotReady selector=%u; its later calls fail until restart\n",
            role==GPUD_DEVICE_GPU?"GPU":"display",selector);
    gpud_device_fail(role);
    return result;
}
static int failed_gpu_call(unsigned int role,uint32_t selector,const uint64_t *input,uint32_t count)
{
    return role==GPUD_DEVICE_GPU && (selector==kPIEGfxGPUSuspendAck || selector==kPIEGfxDisableInterrupt ||
        (selector==kPIEGfxGPUPowerState && count==1 && input && (input[0]==kPIEGfxTargetMali || input[0]==kPIEGfxTargetAdreno)) ||
        (selector==kPIEGfxGPUPower && count==2 && input && input[1]==kPIEGfxPowerOff));
}
kern_return_t gpud_device_method(io_connect_t client,uint32_t selector,const uint64_t *input,uint32_t count,
    const void *structure,size_t length,uint64_t *output,uint32_t *output_count,void *reply,size_t *reply_size)
{
    unsigned int role=client_role(client);
    if (client && client==__atomic_load_n(&clients[kPIEGfxDisplayClient],__ATOMIC_ACQUIRE) &&
        selector==kPIEGfxReleaseDisplay && !count && !length && !output && !output_count && !reply && !reply_size) {
        kern_return_t result=IOConnectCallMethod(client,selector,input,count,structure,length,output,output_count,reply,reply_size);
        __atomic_store_n(&released_display,client,__ATOMIC_RELEASE);
        return result;
    }
    if (client && client==__atomic_load_n(&released_display,__ATOMIC_ACQUIRE)) return kIOReturnNotOpen;
    if (role<GPUD_DEVICE_COUNT && gpud_device_error(role) && !failed_gpu_call(role,selector,input,count)) return kIOReturnNotReady;
    return device_result(role,selector,IOConnectCallMethod(client,selector,input,count,structure,length,output,output_count,reply,reply_size));
}
kern_return_t gpud_device_scalar(io_connect_t client,uint32_t selector,const uint64_t *input,uint32_t count,
    uint64_t *output,uint32_t *output_count)
{
    return gpud_device_method(client,selector,input,count,NULL,0,output,output_count,NULL,NULL);
}
kern_return_t gpud_device_structure(io_connect_t client,uint32_t selector,const void *input,size_t size,void *output,size_t *output_size)
{
    return gpud_device_method(client,selector,NULL,0,input,size,NULL,NULL,output,output_size);
}
kern_return_t gpud_device_map(io_connect_t client,uint32_t type,mach_port_t task,mach_vm_address_t *address,mach_vm_size_t *length,IOOptionBits options)
{
    unsigned int role=client_role(client);
    if (client && client==__atomic_load_n(&released_display,__ATOMIC_ACQUIRE)) return kIOReturnNotOpen;
    if (role<GPUD_DEVICE_COUNT && gpud_device_error(role)) return kIOReturnNotReady;
    return device_result(role,UINT32_MAX,IOConnectMapMemory64(client,type,task,address,length,options));
}
