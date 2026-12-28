#include <mm/pmm.h>
#include <limine.h>
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifndef PMM_MAX_ORDER
#define PMM_MAX_ORDER 14
#endif

#ifndef PMM_MAX_REGIONS
#define PMM_MAX_REGIONS 32
#endif

static uint64_t hoffset = 0;
uint64_t pmm_get_hhdmoffset(void) { return hoffset; }

static void *pmm_memset(void *s, int c, size_t n)
{
    uint8_t *p = (uint8_t *)s;
    while (n--) *p++ = (uint8_t)c;
    return s;
}

struct free_block {
    struct free_block *next;
    struct free_block *prev;
};

struct buddy {
    uint64_t base;
    uint64_t num_pages;
    uint64_t meta_pages;
    uint8_t *state[PMM_MAX_ORDER];
    struct free_block *free_list[PMM_MAX_ORDER];
    size_t free_count;
};

static struct buddy buddies[PMM_MAX_REGIONS];
static int num_buddies = 0;

static inline bool bit_test(const uint8_t *bm, uint64_t i)
{
    return (bm[i >> 3] >> (i & 7)) & 1u;
}
static inline void bit_set(uint8_t *bm, uint64_t i)
{
    bm[i >> 3] |= (uint8_t)(1u << (i & 7));
}
static inline void bit_clear(uint8_t *bm, uint64_t i)
{
    bm[i >> 3] &= (uint8_t)~(1u << (i & 7));
}

static void list_push(struct free_block **head, struct free_block *b)
{
    b->prev = NULL;
    b->next = *head;
    if (*head) (*head)->prev = b;
    *head = b;
}

static void list_remove(struct free_block **head, struct free_block *b)
{
    if (b->prev) b->prev->next = b->next;
    else         *head = b->next;
    if (b->next) b->next->prev = b->prev;
    b->next = b->prev = NULL;
}

static uint64_t bitmap_bytes(uint64_t num_pages, int order)
{
    uint64_t n = num_pages >> order;
    return (n + 7) / 8;
}

static inline uint64_t to_hhdm_addr(uint64_t a)
{
    if (!hoffset) return a;
    if (a >= hoffset) return a;
    return a + hoffset;
}

void pmm_init(struct limine_memmap_response *memmap, uint64_t hhdm_offset)
{
    num_buddies = 0;
    if (!memmap) return;
    hoffset = hhdm_offset;
    for (uint64_t e = 0; e < memmap->entry_count; e++) {
        struct limine_memmap_entry *ent = memmap->entries[e];
        if (!ent || ent->type != LIMINE_MEMMAP_USABLE) continue;
        if (num_buddies >= PMM_MAX_REGIONS) break;
        if (ent->base > UINT64_MAX - ent->length) continue;
        uint64_t base = ent->base + hoffset;
        if (base < ent->base) continue;
        uint64_t size = ent->length;
        uint64_t base_aligned = (base + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
        if (base_aligned < base) continue;
        if (base_aligned >= base + size) continue;
        size -= (base_aligned - base);
        size &= ~(PAGE_SIZE - 1);
        uint64_t num_pages = size / PAGE_SIZE;
        if (num_pages < 16) continue;
        uint64_t meta_bytes = 0;
        for (int o = 0; o < PMM_MAX_ORDER; o++)
            meta_bytes += bitmap_bytes(num_pages, o);
        uint64_t meta_pages = (meta_bytes + PAGE_SIZE - 1) / PAGE_SIZE;
        if (meta_pages >= num_pages) continue;
        struct buddy *b = &buddies[num_buddies];
        pmm_memset(b, 0, sizeof(*b));
        b->base = base_aligned;
        b->num_pages = num_pages;
        b->meta_pages = meta_pages;
        uint64_t off = 0;
        for (int o = 0; o < PMM_MAX_ORDER; o++) {
            b->state[o] = (uint8_t *)(uintptr_t)(b->base + off);
            off += bitmap_bytes(num_pages, o);
        }
        pmm_memset((void *)(uintptr_t)b->base, 0, meta_pages * PAGE_SIZE);
        uint64_t pg = meta_pages;
        while (pg < num_pages) {
            uint64_t remaining = num_pages - pg;
            int o = 0;
            while (o < PMM_MAX_ORDER - 1
                   && ((pg & ((1ull << (o + 1)) - 1)) == 0)
                   && ((1ull << (o + 1)) <= remaining))
            {
                o++;
            }
            uint64_t idx = pg >> o;
            bit_set(b->state[o], idx);
            struct free_block *fb =
                (struct free_block *)(uintptr_t)(b->base + pg * PAGE_SIZE);
            list_push(&b->free_list[o], fb);
            b->free_count += (1ull << o);
            pg += (1ull << o);
        }
        num_buddies++;
    }
}

static void *buddy_alloc_order(struct buddy *b, int req_order)
{
    if (req_order < 0 || req_order >= PMM_MAX_ORDER) return NULL;
    for (int o = req_order; o < PMM_MAX_ORDER; o++) {
        uint64_t nblocks = b->num_pages >> o;
        for (uint64_t i = 0; i < nblocks; i++) {
            if (!bit_test(b->state[o], i)) continue;
            uint64_t pg = i << o;
            struct free_block *fb =
                (struct free_block *)(uintptr_t)(b->base + pg * PAGE_SIZE);
            list_remove(&b->free_list[o], fb);
            bit_clear(b->state[o], i);
            b->free_count -= (1ull << o);
            uint64_t cur_i = i;
            int cur_o = o;
            while (cur_o > req_order) {
                cur_o--;
                uint64_t right_i = (cur_i << 1) | 1;
                uint64_t right_pg = right_i << cur_o;
                struct free_block *rb =
                    (struct free_block *)(uintptr_t)(b->base + right_pg * PAGE_SIZE);
                list_push(&b->free_list[cur_o], rb);
                bit_set(b->state[cur_o], right_i);
                b->free_count += (1ull << cur_o);
                cur_i <<= 1;
            }
            uint64_t out_pg = cur_i << req_order;
            return (void *)(uintptr_t)(b->base + out_pg * PAGE_SIZE);
        }
    }
    return NULL;
}

static void buddy_free_order(struct buddy *b, void *addr, int order)
{
    if (!addr || order < 0 || order >= PMM_MAX_ORDER) return;
    uint64_t a = (uint64_t)(uintptr_t)addr;
    if (a < b->base) return;
    uint64_t off = a - b->base;
    uint64_t block_bytes = PAGE_SIZE << order;
    if (off % block_bytes) return;
    uint64_t pg = off / PAGE_SIZE;
    if (pg + (1ull << order) > b->num_pages) return;
    uint64_t i = pg >> order;
    b->free_count += (1ull << order);
    while (order < PMM_MAX_ORDER - 1) {
        uint64_t buddy_i = i ^ 1;
        if (!bit_test(b->state[order], buddy_i)) break;
        uint64_t buddy_pg = buddy_i << order;
        struct free_block *fb =
            (struct free_block *)(uintptr_t)(b->base + buddy_pg * PAGE_SIZE);
        list_remove(&b->free_list[order], fb);
        bit_clear(b->state[order], buddy_i);
        i >>= 1;
        order++;
    }
    struct free_block *fb =
        (struct free_block *)(uintptr_t)(b->base + (i << order) * PAGE_SIZE);
    list_push(&b->free_list[order], fb);
    bit_set(b->state[order], i);
}

void *pmm_alloc_order(int order)
{
    for (int i = 0; i < num_buddies; i++) {
        void *p = buddy_alloc_order(&buddies[i], order);
        if (p) return p;
    }
    return NULL;
}

void pmm_free_order(void *addr, int order)
{
    if (!addr) return;
    uint64_t v = to_hhdm_addr((uint64_t)(uintptr_t)addr);
    for (int i = 0; i < num_buddies; i++) {
        struct buddy *b = &buddies[i];
        if (v >= b->base && v < b->base + b->num_pages * PAGE_SIZE) {
            buddy_free_order(b, (void *)(uintptr_t)v, order);
            return;
        }
    }
}

void *pmm_alloc_pages(size_t count, int *out_order)
{
    if (count == 0) return NULL;
    int order = 0;
    while (((size_t)1 << order) < count) order++;
    if (order >= PMM_MAX_ORDER) return NULL;
    void *p = pmm_alloc_order(order);
    if (p && out_order) *out_order = order;
    return p;
}

static int pages_to_order(size_t pages)
{
    if (pages == 0) return -1;
    if (pages > ((size_t)1 << (PMM_MAX_ORDER - 1))) return -1;
    int order = 0;
    while (((size_t)1 << order) < pages) order++;
    return order;
}

void *pmm_alloc(size_t pages)
{
    int order = pages_to_order(pages);
    if (order < 0) return NULL;
    for (int i = 0; i < num_buddies; i++) {
        void *virt = buddy_alloc_order(&buddies[i], order);
        if (!virt) continue;
        uint64_t phys = (uint64_t)(uintptr_t)virt - hoffset;
        if (!hoffset || phys + hoffset == (uint64_t)(uintptr_t)virt)
            return (void *)(uintptr_t)phys;
    }
    return NULL;
}

void pmm_free(void *addr, size_t pages)
{
    if (!addr) return;
    int order = pages_to_order(pages);
    if (order < 0) return;
    uint64_t v = to_hhdm_addr((uint64_t)(uintptr_t)addr);
    for (int i = 0; i < num_buddies; i++) {
        struct buddy *b = &buddies[i];
        if (v >= b->base && v < b->base + b->num_pages * PAGE_SIZE) {
            buddy_free_order(b, (void *)(uintptr_t)v, order);
            return;
        }
    }
}

size_t pmm_total_pages(void)
{
    size_t t = 0;
    for (int i = 0; i < num_buddies; i++) t += buddies[i].num_pages;
    return t;
}

size_t pmm_free_pages_count(void)
{
    size_t t = 0;
    for (int i = 0; i < num_buddies; i++) t += buddies[i].free_count;
    return t;
}
