#ifndef VMM_H
#define VMM_H

#include <stdint.h>
#include <stddef.h>
#include <limine.h>

struct page_table {
    uint64_t data[512];
};

#define PTE_PRESENT         (1ULL << 0)
#define PTE_WRITABLE        (1ULL << 1)
#define PTE_USER            (1ULL << 2)
#define PTE_WRITE_THROUGH   (1ULL << 3)
#define PTE_CACHE_DISABLE   (1ULL << 4)
#define PTE_ACCESSED        (1ULL << 5)
#define PTE_DIRTY           (1ULL << 6)
#define PTE_HUGE            (1ULL << 7)
#define PTE_GLOBAL          (1ULL << 8)
#define PTE_NX              (1ULL << 63)  

#define PTE_PAT             (1ULL << 7)
#define PTE_PAT_PDE         (1ULL << 12)

#define PTE_KERNEL_RW       (PTE_PRESENT | PTE_WRITABLE)
#define PTE_USER_RW         (PTE_PRESENT | PTE_WRITABLE | PTE_USER)
#define PTE_USER_RO         (PTE_PRESENT | PTE_USER)
#define PTE_KERNEL_RO       (PTE_PRESENT)

#define PTE_ADDR_MASK       0x000FFFFFFFFFF000ULL
#define PTE_FLAGS_MASK      (~PTE_ADDR_MASK)
#define PTE_ADDR(entry)     ((entry) & PTE_ADDR_MASK)
#define PTE_FLAGS(entry)    ((entry) & PTE_FLAGS_MASK)
#define PTE_MAKE(addr, flags) \
    (((uint64_t)(addr) & PTE_ADDR_MASK) | ((uint64_t)(flags) & PTE_FLAGS_MASK))
#define PTE_SET_FLAGS(entry, flags) \
    (((entry) & PTE_ADDR_MASK) | ((uint64_t)(flags) & PTE_FLAGS_MASK))
#define PTE_SET_ADDR(entry, addr) \
    (((entry) & PTE_FLAGS_MASK) | ((uint64_t)(addr) & PTE_ADDR_MASK))

#define PAGE_OFFSET(vaddr)  ((uint64_t)(vaddr) & 0xFFF)

#define PML4_INDEX(vaddr)   (((uint64_t)(vaddr) >> 39) & 0x1FF)
#define PDPT_INDEX(vaddr)   (((uint64_t)(vaddr) >> 30) & 0x1FF)
#define PD_INDEX(vaddr)     (((uint64_t)(vaddr) >> 21) & 0x1FF)
#define PT_INDEX(vaddr)     (((uint64_t)(vaddr) >> 12) & 0x1FF)

static inline uint64_t read_cr3(void)
{
    uint64_t v;
    __asm__ volatile("mov %%cr3, %0" : "=r"(v) :: "memory");
    return v;
}

static inline void write_cr3(uint64_t phys_pml4)
{
    __asm__ volatile("mov %0, %%cr3" :: "r"(phys_pml4) : "memory");
}

struct page_table* get_kernel_pml4(void);
void vmm_init(struct limine_memmap_response *memmap, uint64_t hhdm_offset);
int vmm_map_page(struct page_table* pml4, uint64_t phys, uint64_t virt, uint64_t flags);
int vmm_unmap_page(struct page_table *pml4, uint64_t virt);
void *vmm_map_mmio(uint64_t phys, size_t size, uint64_t flags);


#endif