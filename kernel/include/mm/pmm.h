#ifndef PMM_H
#define PMM_H

#include <stdint.h>
#include <stddef.h>
#include <limine.h>

#define PAGE_SIZE 4096ULL

void pmm_init(struct limine_memmap_response *memmap, uint64_t hhdm_offset);

void *pmm_alloc(size_t pages);
void pmm_free(void *addr, size_t pages);

size_t pmm_total_pages(void);
size_t pmm_free_pages_count(void);

uint64_t pmm_get_hhdmoffset(void);

#endif