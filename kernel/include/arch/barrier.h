#ifndef __ARCH_BARRIER_H
#define __ARCH_BARRIER_H

/* OSL: барьеры x86-64 для libpayload (mfence/lfence/pause) */
#define mb()  __asm__ volatile("mfence" ::: "memory")
#define wmb() __asm__ volatile("mfence" ::: "memory")
#define rmb() __asm__ volatile("lfence" ::: "memory")

static inline void cpu_relax(void)
{
	__asm__ volatile("pause");
}

#endif
