#include <stdint.h>
#include <stddef.h>
#include <cpu/gdt.h>
#include <memory.h>

struct GDT {
    uint32_t base;
    uint32_t limit;
    uint8_t  access_byte;
    uint8_t  flags;
};

struct tss64 {
    uint32_t reserved0;
    uint64_t rsp0;
    uint64_t rsp1;
    uint64_t rsp2;
    uint64_t reserved1;
    uint64_t ist[7];
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iomap_base;
} __attribute__((packed));

struct tss_descriptor {
    uint16_t limit_low;
    uint16_t base_low;
    uint8_t  base_mid;
    uint8_t  access;
    uint8_t  limit_high_flags;
    uint8_t  base_high;
    uint32_t base_upper;
    uint32_t reserved;
} __attribute__((packed));

struct gdt_ptr {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

static inline void lgdt(const struct gdt_ptr *p)
{
    __asm__ volatile("lgdt (%0)" :: "r"(p) : "memory");
}

static inline void ltr(uint16_t selector)
{
    __asm__ volatile("ltr %0" :: "r"(selector));
}

static inline void reload_segments(void)
{
    __asm__ volatile(
        "pushq $0x08\n"
        "leaq 1f(%%rip), %%rax\n"
        "pushq %%rax\n"
        "lretq\n"
        "1:\n"
        "movw $0x10, %%ax\n"
        "movw %%ax, %%ds\n"
        "movw %%ax, %%es\n"
        "movw %%ax, %%ss\n"
        "movw %%ax, %%fs\n"
        "movw %%ax, %%gs\n"
        :
        :
        : "rax", "memory"
    );
}

static struct GDT            gdt[6];
static struct gdt_ptr        gdtr;
static struct tss64          tss;
static struct tss_descriptor tss_desc;

void encodeGdtEntry(uint8_t *target, struct GDT source) {   
    target[0] = source.limit & 0xFF;
    target[1] = (source.limit >> 8) & 0xFF;
    target[6] = (source.limit >> 16) & 0x0F;
    
    target[2] = source.base & 0xFF;
    target[3] = (source.base >> 8) & 0xFF;
    target[4] = (source.base >> 16) & 0xFF;
    target[7] = (source.base >> 24) & 0xFF;
    
    target[5] = source.access_byte;
    
    target[6] |= (source.flags << 4);
}

static void encode_tss_descriptor(struct tss_descriptor *d,
                                  uint64_t base, uint32_t limit)
{
    d->limit_low        = (uint16_t)(limit & 0xFFFF);
    d->base_low         = (uint16_t)(base & 0xFFFF);
    d->base_mid         = (uint8_t )((base >> 16) & 0xFF);
    d->access           = 0x89;
    d->limit_high_flags = (uint8_t )((limit >> 16) & 0x0F);
    d->base_high        = (uint8_t )((base >> 24) & 0xFF);
    d->base_upper       = (uint32_t)(base >> 32);
    d->reserved         = 0;
}

void gdt_init(void)
{
    uint8_t *gdt_bytes = (uint8_t *)gdt;

    gdt[0] = (struct GDT){ 0, 0, 0, 0 };

    gdt[1] = (struct GDT){
        .base = 0, .limit = 0xFFFFF,
        .access_byte = GDT_ACCESS_KERNEL_CODE,
        .flags       = GDT_FLAGS_LONG_CODE,
    };

    gdt[2] = (struct GDT){
        .base = 0, .limit = 0xFFFFF,
        .access_byte = GDT_ACCESS_KERNEL_DATA,
        .flags       = GDT_FLAGS_KERNEL_DATA,
    };

    gdt[3] = (struct GDT){
        .base = 0, .limit = 0xFFFFF,
        .access_byte = GDT_ACCESS_USER_CODE,
        .flags       = GDT_FLAGS_LONG_CODE,
    };

    gdt[4] = (struct GDT){
        .base = 0, .limit = 0xFFFFF,
        .access_byte = GDT_ACCESS_USER_DATA,
        .flags       = GDT_FLAGS_USER_DATA,
    };

    for (int i = 0; i < 5; i++)
        encodeGdtEntry(gdt_bytes + i * 8, gdt[i]);

    memset(&tss, 0, sizeof(tss));
    tss.iomap_base = sizeof(tss);

    encode_tss_descriptor(&tss_desc, (uint64_t)(uintptr_t)&tss,
                          sizeof(tss) - 1);
    memcpy(gdt_bytes + 5 * 8, &tss_desc, sizeof(tss_desc));

    gdtr.limit = sizeof(gdt) - 1;
    gdtr.base  = (uint64_t)(uintptr_t)&gdt;
    lgdt(&gdtr);
    reload_segments();

    ltr(GDT_TSS);
}

void gdt_set_rsp0(uint64_t rsp0) {
    tss.rsp0 = rsp0;
}

uint64_t gdt_get_rsp0(void) {
    return tss.rsp0;
}