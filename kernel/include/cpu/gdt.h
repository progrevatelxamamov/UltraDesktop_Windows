#ifndef GDT_H
#define GDT_H

#include <stdint.h>

#define GDT_ACCESS_PRESENT      (1 << 7)
#define GDT_ACCESS_RING0        (0 << 5)
#define GDT_ACCESS_RING3        (3 << 5)
#define GDT_ACCESS_S_CODE_DATA  (1 << 4)
#define GDT_ACCESS_E_CODE       (1 << 3)
#define GDT_ACCESS_DC           (1 << 2)
#define GDT_ACCESS_RW           (1 << 1)
#define GDT_ACCESS_ACCESSED     (1 << 0)

#define GDT_ACCESS_KERNEL_CODE \
    (GDT_ACCESS_PRESENT | GDT_ACCESS_RING0 | GDT_ACCESS_S_CODE_DATA | \
     GDT_ACCESS_E_CODE | GDT_ACCESS_RW)

#define GDT_ACCESS_KERNEL_DATA \
    (GDT_ACCESS_PRESENT | GDT_ACCESS_RING0 | GDT_ACCESS_S_CODE_DATA | \
     GDT_ACCESS_RW)

#define GDT_ACCESS_USER_CODE \
    (GDT_ACCESS_PRESENT | GDT_ACCESS_RING3 | GDT_ACCESS_S_CODE_DATA | \
     GDT_ACCESS_E_CODE | GDT_ACCESS_RW)

#define GDT_ACCESS_USER_DATA \
    (GDT_ACCESS_PRESENT | GDT_ACCESS_RING3 | GDT_ACCESS_S_CODE_DATA | \
     GDT_ACCESS_RW)

#define GDT_FLAG_GRANULARITY    (1 << 3)
#define GDT_FLAG_DB             (1 << 2)
#define GDT_FLAG_LONG           (1 << 1)
#define GDT_FLAG_AVL            (1 << 0)

#define GDT_FLAGS_KERNEL_DATA   (GDT_FLAG_GRANULARITY | GDT_FLAG_DB)
#define GDT_FLAGS_KERNEL_CODE   (GDT_FLAG_GRANULARITY | GDT_FLAG_DB)
#define GDT_FLAGS_USER_DATA     (GDT_FLAG_GRANULARITY | GDT_FLAG_DB)
#define GDT_FLAGS_USER_CODE     (GDT_FLAG_GRANULARITY | GDT_FLAG_DB)
#define GDT_FLAGS_LONG_CODE     (GDT_FLAG_GRANULARITY | GDT_FLAG_LONG)

#define GDT_NULL         0x00
#define GDT_KERNEL_CODE  0x08
#define GDT_KERNEL_DATA  0x10
#define GDT_USER_CODE    0x18
#define GDT_USER_DATA    0x20
#define GDT_TSS          0x28

void gdt_init(void);
void gdt_set_rsp0(uint64_t rsp0);
uint64_t gdt_get_rsp0(void);

#endif