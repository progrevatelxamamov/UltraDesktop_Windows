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

static int split_huge(uint64_t *entry, uint64_t child_size, int child_huge) {
    uint64_t orig = *entry;
    if (!(orig & PTE_PRESENT) || !(orig & PTE_HUGE)) return 0;
    uint64_t base = PTE_ADDR(orig);
    uint64_t flags = PTE_FLAGS(orig) & (PTE_PRESENT | PTE_WRITABLE | PTE_USER |
        PTE_WRITE_THROUGH | PTE_CACHE_DISABLE | PTE_ACCESSED | PTE_DIRTY |
        PTE_GLOBAL | PTE_NX);
    void *mem = pmm_alloc(1);
    if (!mem) return -1;
    uint64_t new_phys = (uint64_t)(uintptr_t)mem;
    struct page_table *table = (struct page_table *)(uintptr_t)(new_phys + hoffset);
    if (!hoffset) return -1;
    memset(table, 0, PAGE_SIZE);
    uint64_t child_flags = flags | (child_huge ? PTE_HUGE : 0);
    for (uint64_t i = 0; i < 512; i++)
        table->data[i] = PTE_MAKE(base + i * child_size, child_flags);
    *entry = PTE_MAKE(new_phys, flags | PTE_PRESENT | PTE_WRITABLE);
    invlpg(hoffset + new_phys);
    return 0;
}

static struct page_table *descend(uint64_t *entry, uint64_t interm_flags,
                                  uint64_t child_size, int child_huge, int create, int allow_split) {
    if (!(*entry & PTE_PRESENT)) {
        if (!create) return NULL;
        void *mem = pmm_alloc(1);
        if (!mem) return NULL;
        uint64_t phys = (uint64_t)(uintptr_t)mem;
        struct page_table *table = (struct page_table *)(uintptr_t)(phys + hoffset);
        if (!hoffset) return NULL;
        memset(table, 0, PAGE_SIZE);
        *entry = PTE_MAKE(phys, interm_flags);
        return table;
    }
    if (allow_split && (*entry & PTE_HUGE)) {
        if (split_huge(entry, child_size, child_huge) != 0) return NULL;
    } else {
        *entry |= (interm_flags & (PTE_PRESENT | PTE_WRITABLE | PTE_USER));
    }
    return (struct page_table *)(uintptr_t)(PTE_ADDR(*entry) + hoffset);
}

int vmm_map_page(struct page_table *pml4, uint64_t phys, uint64_t virt, uint64_t flags) {
    if (!pml4 || !hoffset) return -1;
    uint64_t interm = PTE_PRESENT | PTE_WRITABLE | (flags & PTE_USER);
    struct page_table *t = pml4;
    t = descend(&t->data[PML4_INDEX(virt)], interm, 1ULL << 30, 1, 1, 0);
    if (!t) return -1;
    t = descend(&t->data[PDPT_INDEX(virt)], interm, 1ULL << 21, 1, 1, 1);
    if (!t) return -1;
    t = descend(&t->data[PD_INDEX(virt)], interm, PAGE_SIZE, 0, 1, 1);
    if (!t) return -1;
    t->data[PT_INDEX(virt)] = PTE_MAKE(phys, flags);
    invlpg(virt);
    return 0;
}

int vmm_unmap_page(struct page_table *pml4, uint64_t virt) {
    if (!pml4 || !hoffset) return -1;
    uint64_t interm = PTE_PRESENT | PTE_WRITABLE;
    struct page_table *t = pml4;
    t = descend(&t->data[PML4_INDEX(virt)], interm, 1ULL << 30, 1, 0, 0);
    if (!t) return 0;
    t = descend(&t->data[PDPT_INDEX(virt)], interm, 1ULL << 21, 1, 0, 1);
    if (!t) return 0;
    t = descend(&t->data[PD_INDEX(virt)], interm, PAGE_SIZE, 0, 0, 1);
    if (!t) return 0;
    t->data[PT_INDEX(virt)] = 0;
    invlpg(virt);
    return 0;
}

void *vmm_map_mmio(uint64_t phys, size_t size, uint64_t flags) {
    if (!kernel_pml4 || !hoffset || !size) return NULL;
    uint64_t start = phys & ~(PAGE_SIZE - 1);
    uint64_t end = phys + size;
    if (end < phys || end > UINT64_MAX - (PAGE_SIZE - 1)) return NULL;
    end = (end + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    for (uint64_t p = start; p < end; p += PAGE_SIZE) {
        if (vmm_map_page(kernel_pml4, p, hoffset + p, flags) != 0)
            return NULL;
    }
    return (void *)(uintptr_t)(hoffset + phys);
}

void vmm_init(struct limine_memmap_response *memmap, uint64_t hhdm_offset) {
    (void)memmap;
    hoffset = hhdm_offset;
    kernel_pml4 = (struct page_table*)(((uint64_t)read_cr3()) + hhdm_offset);
}
