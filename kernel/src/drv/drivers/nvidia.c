// Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git
#include <drv/nvidia.h>
#include <drv/drvm.h>
#include <mm/malloc.h>
#include <mm/vmm.h>
#include <mm/pmm.h>
#include <memory.h>
#include <klog.h>
#include <errno.h>

#define NV_CLASS_DISPLAY     0x03
#define NV_SUBCLASS_VGA      0x00
#define NV_SUBCLASS_3D       0x02
#define NV_PMC_BOOT_0        0x000000u
#define NV_PMC_BOOT_42       0x000A00u
#define NV_PROM_BASE         0x300000u
#define NV_ROM_WINDOW        0x100000u
#define NV_ROM_HEADER        0x200
#define NV_PCI_COMMAND       0x04
#define NV_COMMAND_MEMORY    (1u << 1)
#define NV_MMIO_FLAGS                                                                \
    (PTE_PRESENT | PTE_WRITABLE | PTE_NX | PTE_CACHE_DISABLE | PTE_WRITE_THROUGH)

bool nvidia_is_bad_read(uint32_t v)
{
    return v == 0xFFFFFFFFu || v == 0 || (v & 0xFFF00000u) == 0xBAD00000u;
}

bool nvidia_is_bad_read_nonzero(uint32_t v)
{
    return v != 0 && nvidia_is_bad_read(v);
}

struct nvidia_chip_id nvidia_decode_boot0(uint32_t boot0)
{
    struct nvidia_chip_id id;
    id.chipset = (uint16_t)((boot0 >> 20) & 0x1FF);
    id.revision = (uint8_t)(boot0 & 0xFF);
    return id;
}

const char *nvidia_chip_name(uint16_t chipset)
{
    switch (chipset) {
    case 0x162: return "TU102";
    case 0x164: return "TU104";
    case 0x166: return "TU106";
    case 0x167: return "TU117";
    case 0x168: return "TU116";
    case 0x172: return "GA102";
    case 0x173: return "GA103";
    case 0x174: return "GA104";
    case 0x176: return "GA106";
    case 0x177: return "GA107";
    case 0x192: return "AD102";
    case 0x193: return "AD103";
    case 0x194: return "AD104";
    case 0x196: return "AD106";
    case 0x197: return "AD107";
    default: return NULL;
    }
}

const char *nvidia_family_name(uint16_t chipset)
{
    switch (chipset & 0x1F0) {
    case 0x160: return "Turing";
    case 0x170: return "Ampere";
    case 0x190: return "Ada Lovelace";
    case 0x1A0: return "Blackwell";
    default: return NULL;
    }
}

struct nvidia_rom_info nvidia_parse_rom(const uint8_t *rom, int len)
{
    struct nvidia_rom_info info;
    memset(&info, 0, sizeof(info));
    if (len < 0x1A || rom[0] != 0x55 || rom[1] != 0xAA)
        return info;
    int pcir = rom[0x18] | (rom[0x19] << 8);
    if (pcir < 0x1A || pcir + 0x18 > len)
        return info;
    const uint8_t *p = rom + pcir;
    if (p[0] != 'P' || p[1] != 'C' || p[2] != 'I' || p[3] != 'R')
        return info;
    info.valid = true;
    info.vendor = (uint16_t)(p[4] | (p[5] << 8));
    info.device = (uint16_t)(p[6] | (p[7] << 8));
    info.image_bytes = (uint32_t)(p[0x10] | (p[0x11] << 8)) * 512;
    info.code_type = p[0x14];
    info.last_image = (p[0x15] & 0x80) != 0;
    return info;
}

struct nvidia_card_state nvidia_decode_state(const struct nvidia_state_regs *r)
{
    struct nvidia_card_state s;
    memset(&s, 0, sizeof(s));
    s.gfw_readable = (r->gfw_mask & 1) != 0 && !nvidia_is_bad_read(r->gfw_mask);
    s.gfw_progress = (uint8_t)(r->gfw_boot & 0xFF);
    s.gfw_done = s.gfw_readable && s.gfw_progress == 0xFF;
    s.display_present =
        !nvidia_is_bad_read_nonzero(r->display_fuse) && !(r->display_fuse & 1);
    uint32_t mag = (r->memory_range >> 4) & 0x3F;
    uint32_t scale = r->memory_range & 0xF;
    s.ecc = (r->memory_range & (1u << 30)) != 0;
    s.vidmem_mb = mag << scale;
    s.usable_mb = r->usable_mb;
    if (!nvidia_is_bad_read_nonzero(r->wpr2_hi) &&
        !nvidia_is_bad_read_nonzero(r->wpr2_lo) && (r->wpr2_hi >> 4)) {
        s.wpr2_set = true;
        s.wpr2_lo = (uint64_t)(r->wpr2_lo >> 4) << 12;
        s.wpr2_hi = (uint64_t)(r->wpr2_hi >> 4) << 12;
    }
    s.vga_workspace_valid =
        !nvidia_is_bad_read_nonzero(r->vga_workspace) && (r->vga_workspace & (1u << 3));
    if (s.vga_workspace_valid)
        s.vga_workspace = (uint64_t)(r->vga_workspace >> 8) << 16;
    return s;
}

uint64_t nvidia_usable_fb_bytes(uint16_t chipset,
                                const struct nvidia_card_state *s)
{
    uint32_t mb = chipset >= 0x172 ? s->usable_mb : s->vidmem_mb;
    return (uint64_t)mb << 20;
}

uint64_t nvidia_vga_workspace_base(uint64_t fb_bytes,
                                   const struct nvidia_card_state *s)
{
    uint64_t base = fb_bytes - (1ull << 20);
    if (!s->display_present || !s->vga_workspace_valid)
        return base;
    return s->vga_workspace < base ? fb_bytes - (128ull << 10)
                                    : s->vga_workspace;
}

struct nvidia_falcon_state nvidia_decode_falcon(uint32_t cpuctl,
                                                uint32_t riscv_cpuctl)
{
    struct nvidia_falcon_state f;
    memset(&f, 0, sizeof(f));
    f.falcon_readable = !nvidia_is_bad_read_nonzero(cpuctl);
    f.riscv_readable = !nvidia_is_bad_read_nonzero(riscv_cpuctl);
    if (f.falcon_readable)
        f.halted = (cpuctl & (1u << 4)) != 0;
    if (f.riscv_readable) {
        f.riscv_active = (riscv_cpuctl & (1u << 7)) != 0;
        f.riscv_halted = (riscv_cpuctl & (1u << 4)) != 0;
    }
    return f;
}

bool nvidia_needs_gsp(uint16_t chipset)
{
    return chipset >= NVIDIA_FIRST_GSP_CHIPSET;
}

bool nvidia_driver_supports_chip(uint16_t chipset)
{
    return chipset >= 0x190 && chipset <= 0x19F;
}

#define NV_MAX_CARDS 8
static struct nvidia_card *g_cards[NV_MAX_CARDS];
static int g_card_count;

int nvidia_card_count(void)
{
    return g_card_count;
}

struct nvidia_card *nvidia_card_get(int index)
{
    if (index < 0 || index >= g_card_count)
        return NULL;
    return g_cards[index];
}

static uint32_t nv_rd(volatile uint8_t *mmio, uint32_t off)
{
    return *(volatile uint32_t *)(mmio + off);
}

static uint32_t nv_reg_at(uint64_t bar0, uint32_t off)
{
    uint64_t page = bar0 + (off & ~(PAGE_SIZE - 1));
    volatile uint8_t *mmio =
        (volatile uint8_t *)(uintptr_t)vmm_map_mmio(page, PAGE_SIZE, NV_MMIO_FLAGS);
    if (!mmio)
        return 0xFFFFFFFFu;
    return nv_rd(mmio, off & (uint32_t)(PAGE_SIZE - 1));
}

struct nvidia_state_regs nvidia_read_state_regs(const struct nvidia_card *card)
{
    struct nvidia_state_regs r;
    memset(&r, 0, sizeof(r));
    if (!card || !card->mmio_ok)
        return r;
    uint64_t bar0 = card->bar0;
    const uint32_t FALCON_MAILBOX0 = 0x40, FALCON_MAILBOX1 = 0x44;
    const uint32_t FALCON_OS = 0x80, FALCON_CPUCTL = 0x100;
    const uint32_t RISCV_CPUCTL = 0x388;
    r.gfw_mask = nv_reg_at(bar0, 0x118128);
    if (r.gfw_mask & 1)
        r.gfw_boot = nv_reg_at(bar0, 0x118234);
    r.boot_stage_3 = nv_reg_at(bar0, 0x1180F8);
    r.memory_range = nv_reg_at(bar0, 0x100CE0);
    r.usable_mb = nv_reg_at(bar0, 0x1183A4);
    r.display_fuse = nv_reg_at(bar0, 0x820C04);
    r.vga_workspace = nv_reg_at(bar0, 0x625F04);
    r.wpr2_lo = nv_reg_at(bar0, 0x1FA824);
    r.wpr2_hi = nv_reg_at(bar0, 0x1FA828);
    const uint32_t bases[2] = {0x110000, 0x840000};
    struct nvidia_falcon_regs *dst[2] = {&r.gsp, &r.sec2};
    for (int i = 0; i < 2; i++) {
        uint32_t base = bases[i];
        dst[i]->cpuctl = nv_reg_at(bar0, base + FALCON_CPUCTL);
        dst[i]->riscv_cpuctl = nv_reg_at(bar0, base + 0x1000 + RISCV_CPUCTL);
        dst[i]->mailbox0 = nv_reg_at(bar0, base + FALCON_MAILBOX0);
        dst[i]->mailbox1 = nv_reg_at(bar0, base + FALCON_MAILBOX1);
        dst[i]->os = nv_reg_at(bar0, base + FALCON_OS);
    }
    return r;
}

uint32_t nvidia_read_gsp_fuse(const struct nvidia_card *card, uint8_t ucode_id)
{
    if (!card || !card->mmio_ok || !ucode_id || ucode_id > 16)
        return 0xFFFFFFFFu;
    return nv_reg_at(card->bar0, 0x8241C0 + (uint32_t)(ucode_id - 1) * 4);
}

uint32_t nvidia_read_sec2_fuse(const struct nvidia_card *card, uint8_t ucode_id)
{
    if (!card || !card->mmio_ok || !ucode_id || ucode_id > 16)
        return 0xFFFFFFFFu;
    return nv_reg_at(card->bar0, 0x824140 + (uint32_t)(ucode_id - 1) * 4);
}

uint32_t nvidia_read_vbios(const struct nvidia_card *card, uint8_t *buf,
                           uint32_t cap)
{
    if (!card || !card->mmio_ok || !buf || cap < 4)
        return 0;
    if (cap > NV_ROM_WINDOW)
        cap = NV_ROM_WINDOW;
    cap &= ~3u;
    volatile uint8_t *prom = (volatile uint8_t *)(uintptr_t)vmm_map_mmio(
        card->bar0 + NV_PROM_BASE, cap, NV_MMIO_FLAGS);
    if (!prom)
        return 0;
    uint32_t filled = 0;
    while (filled < cap) {
        uint32_t v = nv_rd(prom, filled);
        for (int k = 0; k < 4; k++)
            buf[filled + k] = (uint8_t)(v >> (k * 8));
        filled += 4;
    }
    return filled;
}

static void nvidia_read_rom_header(struct nvidia_card *c)
{
    volatile uint8_t *prom = (volatile uint8_t *)(uintptr_t)vmm_map_mmio(
        c->bar0 + NV_PROM_BASE, NV_ROM_HEADER, NV_MMIO_FLAGS);
    if (!prom)
        return;
    uint8_t head[NV_ROM_HEADER];
    for (int i = 0; i < NV_ROM_HEADER; i += 4) {
        uint32_t v = nv_rd(prom, (uint32_t)i);
        for (int k = 0; k < 4; k++)
            head[i + k] = (uint8_t)(v >> (k * 8));
    }
    c->rom = nvidia_parse_rom(head, NV_ROM_HEADER);
}

static int nvidia_probe(device_t *dev)
{
    if (!dev)
        return -1;
    if (dev->vendor_id != NVIDIA_VENDOR_ID)
        return -1;
    if (dev->class_code != NV_CLASS_DISPLAY)
        return -1;
    if (dev->subclass != NV_SUBCLASS_VGA && dev->subclass != NV_SUBCLASS_3D)
        return -1;
    struct nvidia_card *card =
        (struct nvidia_card *)calloc(1, sizeof(*card));
    if (!card)
        return -1;
    card->found = true;
    card->dev = dev;
    card->bar0 = pci_bar_address(dev, 0);
    card->bar1 = pci_bar_address(dev, 1);
    card->bar3 = pci_bar_address(dev, 3);
    uint32_t cmd = pci_cfg_read32(dev->bus_num, dev->slot, dev->func,
                                  NV_PCI_COMMAND);
    card->memory_decode = (cmd & NV_COMMAND_MEMORY) != 0;
    klog_loginfo("[nvidia] %02x:%02x.%x %04x BAR0 0x%llx memory %s\n\r",
                 dev->bus_num, dev->slot, dev->func, dev->product_id,
                 (unsigned long long)card->bar0,
                 card->memory_decode ? "on" : "off");
    dev->priv = card;
    if (g_card_count < NV_MAX_CARDS)
        g_cards[g_card_count++] = card;
    if (!card->memory_decode || !card->bar0)
        return 0;
    volatile uint8_t *mmio =
        (volatile uint8_t *)(uintptr_t)vmm_map_mmio(card->bar0, PAGE_SIZE,
                                                     NV_MMIO_FLAGS);
    if (!mmio)
        return 0;
    card->boot0 = nv_rd(mmio, NV_PMC_BOOT_0);
    card->boot42 = nv_rd(mmio, NV_PMC_BOOT_42);
    klog_loginfo("[nvidia] BOOT_0 %08x BOOT_42 %08x\n\r", card->boot0,
                 card->boot42);
    if (nvidia_is_bad_read(card->boot0))
        return 0;
    card->mmio_ok = true;
    card->chip = nvidia_decode_boot0(card->boot0);
    const char *cname = nvidia_chip_name(card->chip.chipset);
    const char *fname = nvidia_family_name(card->chip.chipset);
    klog_loginfo("[nvidia] chipset 0x%03x rev %u %s (%s) GSP %s\n\r",
                 card->chip.chipset, card->chip.revision,
                 cname ? cname : "unknown", fname ? fname : "unknown",
                 nvidia_needs_gsp(card->chip.chipset) ? "required" : "no");
    nvidia_read_rom_header(card);
    if (card->rom.valid)
        klog_loginfo("[nvidia] VBIOS vendor=%04x device=%04x image=%u type=%u last=%d\n\r",
                     card->rom.vendor, card->rom.device, card->rom.image_bytes,
                     card->rom.code_type, card->rom.last_image ? 1 : 0);
    return 0;
}

static int nvidia_drm_set_mode(struct drm_device *dev, int crtc,
                               const struct drm_mode_info *mode)
{
    (void)dev;
    (void)crtc;
    (void)mode;
    return -ENODEV;
}

static const struct drm_driver_ops nvidia_drm_ops = {
    .set_mode = nvidia_drm_set_mode,
    .cleanup = NULL,
};

static int nvidia_start(device_t *dev)
{
    struct nvidia_card *card = dev ? (struct nvidia_card *)dev->priv : NULL;
    if (!card)
        return -1;
    if (card->mmio_ok) {
        struct nvidia_state_regs regs = nvidia_read_state_regs(card);
        struct nvidia_card_state st = nvidia_decode_state(&regs);
        klog_loginfo("[nvidia] GFW %08x/%08x WPR2 %08x-%08x GSP %08x %08x SEC2 %08x %08x\n\r",
                     regs.gfw_mask, regs.gfw_boot, regs.wpr2_lo, regs.wpr2_hi,
                     regs.gsp.cpuctl, regs.gsp.riscv_cpuctl, regs.sec2.cpuctl,
                     regs.sec2.riscv_cpuctl);
        uint64_t usable = nvidia_usable_fb_bytes(card->chip.chipset, &st);
        klog_loginfo("[nvidia] VRAM usable %llu MiB display=%d ecc=%d gsp_supported=%d\n\r",
                     (unsigned long long)(usable >> 20),
                     st.display_present ? 1 : 0, st.ecc ? 1 : 0,
                     nvidia_driver_supports_chip(card->chip.chipset) ? 1 : 0);
    }
    struct drm_device *drm = drm_register_device("nvidia", &nvidia_drm_ops);
    if (drm) {
        card->drm = drm;
        drm->driver_data = card;
        int crtc = drm_add_crtc(drm);
        int conn = drm_add_connector(drm, "NV0", false);
        if (conn >= 0 && crtc >= 0)
            drm->connectors[conn].crtc_mask = 1u << crtc;
        klog_loginfo("[nvidia] DRM device %d registered (no modeset without GSP)\n\r",
                     drm->index);
    }
    return 0;
}

static void nvidia_stop(device_t *dev)
{
    (void)dev;
}

static void nvidia_remove(device_t *dev)
{
    if (!dev)
        return;
    struct nvidia_card *card = (struct nvidia_card *)dev->priv;
    if (card) {
        for (int i = 0; i < g_card_count; i++) {
            if (g_cards[i] == card) {
                g_cards[i] = g_cards[g_card_count - 1];
                g_card_count--;
                break;
            }
        }
        free(card);
        dev->priv = NULL;
    }
}

static const struct driver_ops nvidia_ops = {
    .probe = nvidia_probe,
    .start = nvidia_start,
    .stop = nvidia_stop,
    .remove = nvidia_remove,
    .ioctl = NULL,
};

static driver_t nvidia_driver = {
    .name = "nvidia",
    .vendor_id = NVIDIA_VENDOR_ID,
    .product_id = 0,
    .class_code = NV_CLASS_DISPLAY,
    .subclass = 0,
    .prog_if = 0,
    .bus = BUS_PCI,
    .type = DEV_TYPE_UNKNOWN,
    .ops = &nvidia_ops,
    .priv = NULL,
};

void nvidia_driver_register(void)
{
    register_driver(&nvidia_driver);
}
