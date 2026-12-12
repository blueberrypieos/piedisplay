/* SPDX-License-Identifier: BSD-2-Clause */
/* Copyright (c) 2026 The Blueberry Pie OS Authors */
#ifndef GPUD_GPU_ADDRESS_H
#define GPUD_GPU_ADDRESS_H
#define GPUD_GPU_PTE_BITS 36U
static inline unsigned long long gpud_gpu_address_mask(unsigned int bits)
{
    if (bits<30 || bits>45) return 0;
    if (bits>GPUD_GPU_PTE_BITS) bits=GPUD_GPU_PTE_BITS;
    return (1ULL<<bits)-1;
}
static inline int gpud_gpu_address_fits(unsigned long long bus,unsigned long long length,unsigned long long mask)
{
    return length && mask && bus<=mask && length-1<=mask-bus;
}
struct gpud_dma_range { unsigned long long cpu, bus, length; };
static inline int gpud_dma_cpu_address(const struct gpud_dma_range *ranges,unsigned int count,
    unsigned long long bus,unsigned long long *cpu)
{
    if (!count) { *cpu=bus; return 1; }
    for (unsigned int i=0;i<count;i++) {
        if (!ranges[i].length || bus<ranges[i].bus || bus-ranges[i].bus>=ranges[i].length ||
            ranges[i].cpu>~0ULL-(bus-ranges[i].bus)) continue;
        *cpu=ranges[i].cpu+(bus-ranges[i].bus);
        return 1;
    }
    return 0;
}
#endif
