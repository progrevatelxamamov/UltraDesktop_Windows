#ifndef MCONF_H
#define MCONF_H

#include <stdint.h>
#include <stddef.h>
#include <mm/pmm.h>
#include <stb.h>
#include <klog.h>
#include <errno.h>
#include <stdio.h>

#define MAP_ANONYMOUS 1
#define ENOMEM -1

static inline uint64_t bytes_to_pages(uint64_t bytes)
{
    return (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
}

static inline void *dlm_allocate_pages(size_t bytes) {
    uint64_t phys = (uint64_t)(uintptr_t)pmm_alloc(bytes_to_pages(bytes));
    if (!phys) return NULL;
    return (void *)(uintptr_t)(phys + pmm_get_hhdmoffset());
}

static inline int dlm_release_pages(void *addr, size_t bytes) {
    uint64_t phys = (uint64_t)(uintptr_t)addr - pmm_get_hhdmoffset();
    pmm_free((void *)(uintptr_t)phys, bytes_to_pages(bytes));
    return 0;
}

#define mmap(addr, size, prot, flags, fd, off) \
    dlm_allocate_pages(size)

#define munmap(addr, size) \
    dlm_release_pages((void *)(addr), (size))

#define MORECORE(size)        ((void *)-1)
#define MORECORE_CANNOT_TRIM  1

extern void fprintf(const char *fmt, ...);

#endif