#include <stdint.h>
#include <stddef.h>
#include <limine.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <memory.h>

struct page_table *kernel_pml4;
static uint64_t hoffset = 0;

struct page_table* get_kernel_pml4(void) { return kernel_pml4; }

void invlpg(uint64_t virt) {
    __asm__ volatile("invlpg (%0)" :: "r"(virt) : "memory");
}

void vmm_map_page(struct page_table *pml4, uint64_t phys, uint64_t virt, uint64_t flags) {
    uint64_t pml4_idx = PML4_INDEX(virt);
    uint64_t pdpt_idx = PDPT_INDEX(virt);
    uint64_t pd_idx   = PD_INDEX(virt);
    uint64_t pt_idx   = PT_INDEX(virt);
    
    #define GET_NEXT(table, idx, level_flags) do { \
        uint64_t *e = &(table)->data[(idx)]; \
        if (!(*e & PTE_PRESENT)) { \
            uint64_t base = (uint64_t)pmm_alloc(1); \
            memset((void*)(base + hoffset), 0, PAGE_SIZE); \
            *e = PTE_MAKE(base, (level_flags)); \
        } else if (*e & PTE_HUGE) { \
        } \
        table = (struct page_table*)(PTE_ADDR(*e) + hoffset); \
    } while(0)
    
    struct page_table *t = pml4;
    GET_NEXT(t, pml4_idx, PTE_USER_RW);
    GET_NEXT(t, pdpt_idx, PTE_USER_RW);
    GET_NEXT(t, pd_idx,   PTE_USER_RW);
    
    uint64_t *pte = &t->data[pt_idx];
    if (*pte & PTE_PRESENT) {
        // free old page or update
    }
    *pte = PTE_MAKE(phys, flags);
    invlpg(virt);
}

void vmm_unmap_page(struct page_table *pml4, uint64_t virt) {
    uint64_t pml4_idx = PML4_INDEX(virt);
    uint64_t pdpt_idx = PDPT_INDEX(virt);
    uint64_t pd_idx   = PD_INDEX(virt);
    uint64_t pt_idx   = PT_INDEX(virt);
    
    #define GET_NEXT(table, idx, level_flags) do { \
        uint64_t *e = &(table)->data[(idx)]; \
        if (!(*e & PTE_PRESENT)) { \
            uint64_t base = (uint64_t)pmm_alloc(1); \
            memset((void*)(base + hoffset), 0, PAGE_SIZE); \
            *e = PTE_MAKE(base, (level_flags)); \
        } else if (*e & PTE_HUGE) { \
        } \
        table = (struct page_table*)(PTE_ADDR(*e) + hoffset); \
    } while(0)
    
    struct page_table *t = pml4;
    GET_NEXT(t, pml4_idx, PTE_USER_RW);
    GET_NEXT(t, pdpt_idx, PTE_USER_RW);
    GET_NEXT(t, pd_idx,   PTE_USER_RW);
    
    uint64_t *pte = &t->data[pt_idx];
    *pte = 0;
    invlpg(virt);
}

void vmm_init(struct limine_memmap_response *memmap, uint64_t hhdm_offset) {
    hoffset = hhdm_offset;

    // kernel_pml4 = (struct page_table*)(((uint64_t)pmm_alloc(1)) + hhdm_offset);   
    kernel_pml4 = (struct page_table*)(((uint64_t)read_cr3()) + hhdm_offset);
}