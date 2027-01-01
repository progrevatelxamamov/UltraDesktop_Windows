#ifndef MSR_H
#define MSR_H

#include <stdint.h>

#define MSR_EFER     0xC0000080u
#define MSR_STAR     0xC0000081u
#define MSR_LSTAR    0xC0000082u
#define MSR_FMASK    0xC0000084u
#define MSR_FS_BASE  0xC0000100u
#define MSR_GS_BASE  0xC0000101u
#define MSR_KERNEL_GS_BASE 0xC0000102u

#define EFER_SCE     (1ULL << 0)

static inline uint64_t rdmsr(uint32_t msr)
{
    uint32_t lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static inline void wrmsr(uint32_t msr, uint64_t v)
{
    __asm__ volatile("wrmsr" ::"a"((uint32_t)v), "d"((uint32_t)(v >> 32)), "c"(msr) : "memory");
}

#endif
