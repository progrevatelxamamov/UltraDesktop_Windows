// Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git
#ifndef NVIDIA_H
#define NVIDIA_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <drv/drvf.h>
#include <drm/drm.h>

#define NVIDIA_VENDOR_ID        0x10DE
#define NVIDIA_FIRST_GSP_CHIPSET 0x162

struct nvidia_chip_id {
    uint16_t chipset;
    uint8_t revision;
};

struct nvidia_rom_info {
    bool valid;
    uint16_t vendor;
    uint16_t device;
    uint32_t image_bytes;
    uint8_t code_type;
    bool last_image;
};

struct nvidia_falcon_regs {
    uint32_t cpuctl;
    uint32_t riscv_cpuctl;
    uint32_t mailbox0;
    uint32_t mailbox1;
    uint32_t os;
};

struct nvidia_state_regs {
    uint32_t gfw_mask;
    uint32_t gfw_boot;
    uint32_t boot_stage_3;
    uint32_t memory_range;
    uint32_t usable_mb;
    uint32_t display_fuse;
    uint32_t vga_workspace;
    uint32_t wpr2_lo;
    uint32_t wpr2_hi;
    struct nvidia_falcon_regs gsp;
    struct nvidia_falcon_regs sec2;
};

struct nvidia_card_state {
    bool gfw_readable;
    bool gfw_done;
    bool display_present;
    bool wpr2_set;
    bool vga_workspace_valid;
    bool ecc;
    uint8_t gfw_progress;
    uint32_t vidmem_mb;
    uint32_t usable_mb;
    uint64_t wpr2_lo;
    uint64_t wpr2_hi;
    uint64_t vga_workspace;
};

struct nvidia_falcon_state {
    bool falcon_readable;
    bool riscv_readable;
    bool halted;
    bool riscv_active;
    bool riscv_halted;
};

struct nvidia_card {
    bool found;
    device_t *dev;
    uint64_t bar0;
    uint64_t bar1;
    uint64_t bar3;
    bool memory_decode;
    bool mmio_ok;
    uint32_t boot0;
    uint32_t boot42;
    struct nvidia_chip_id chip;
    struct nvidia_rom_info rom;
    struct drm_device *drm;
};

bool nvidia_is_bad_read(uint32_t v);
bool nvidia_is_bad_read_nonzero(uint32_t v);
struct nvidia_chip_id nvidia_decode_boot0(uint32_t boot0);
const char *nvidia_chip_name(uint16_t chipset);
const char *nvidia_family_name(uint16_t chipset);
struct nvidia_rom_info nvidia_parse_rom(const uint8_t *rom, int len);
struct nvidia_card_state nvidia_decode_state(const struct nvidia_state_regs *r);
struct nvidia_falcon_state nvidia_decode_falcon(uint32_t cpuctl,
                                                 uint32_t riscv_cpuctl);
uint64_t nvidia_usable_fb_bytes(uint16_t chipset,
                                const struct nvidia_card_state *s);
uint64_t nvidia_vga_workspace_base(uint64_t fb_bytes,
                                   const struct nvidia_card_state *s);
bool nvidia_needs_gsp(uint16_t chipset);
bool nvidia_driver_supports_chip(uint16_t chipset);

void nvidia_driver_register(void);
int nvidia_card_count(void);
struct nvidia_card *nvidia_card_get(int index);
struct nvidia_state_regs nvidia_read_state_regs(const struct nvidia_card *card);
uint32_t nvidia_read_gsp_fuse(const struct nvidia_card *card, uint8_t ucode_id);
uint32_t nvidia_read_sec2_fuse(const struct nvidia_card *card, uint8_t ucode_id);
uint32_t nvidia_read_vbios(const struct nvidia_card *card, uint8_t *buf,
                           uint32_t cap);

#endif
