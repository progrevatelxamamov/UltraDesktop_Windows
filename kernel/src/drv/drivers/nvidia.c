// Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git
#include <drv/nvidia.h>
#include <drv/drvm.h>
#include <mm/malloc.h>
#include <mm/vmm.h>
#include <mm/pmm.h>
#include <fs/vfs.h>
#include <scheduler/scheduler.h>
#include <memory.h>
#include <string.h>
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
#define NV_COMMAND_BUSMASTER (1u << 2)
#define NV_PCI_CAP_PTR       0x34
#define NV_PCI_CAP_PM        0x01
#define NV_PCI_PMCSR         0x04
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
    /* GA10x (Ampere, напр. RTX 3050 Laptop GA107=0x177) и AD10x (Ada):
       для обоих в osdata/firmware/nvidia есть booter/bootloader под
       570.144. Раньше здесь стоял только Ada-диапазон, и GSP на Ampere
       не запускался вообще ("старше RTX 40"). TU10x не поддерживаем -
       прошивок под него в репозитории нет. */
    return (chipset >= 0x172 && chipset <= 0x177) ||
           (chipset >= 0x190 && chipset <= 0x19F);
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

uint32_t nvidia_reg_read(uint64_t bar0, uint32_t off)
{
    if (!bar0)
        return 0xFFFFFFFFu;
    return nv_reg_at(bar0, off);
}

void nvidia_reg_write(uint64_t bar0, uint32_t off, uint32_t v)
{
    if (!bar0)
        return;
    uint64_t page = bar0 + (off & ~(PAGE_SIZE - 1));
    volatile uint8_t *mmio =
        (volatile uint8_t *)(uintptr_t)vmm_map_mmio(page, PAGE_SIZE, NV_MMIO_FLAGS);
    if (!mmio)
        return;
    *(volatile uint32_t *)(mmio + (off & (uint32_t)(PAGE_SIZE - 1))) = v;
}

void nvidia_klog_line(const char *line)
{
    if (line)
        klog_loginfo("[nvidia] %s\n\r", line);
}

// Память под DMA ниже предела: pmm_alloc отдаёт первый попавшийся кусок buddy,
// а Falcon и GSP-RM местами адресуют системную память 32 битами. Высокие куски
// не освобождаю сразу, а откладываю в запас: следующий pmm_alloc может дать низкий,
// а отложенный пригодится, когда попросят блок ровно такого размера под предел выше.
struct nv_below_stash {
    uint64_t phys;
    uint32_t pages;
};

uint64_t nvidia_alloc_below(uint32_t pages, uint64_t limit)
{
    static struct nv_below_stash stash[64];
    static int stash_count = 0;
    if (!pages)
        return 0;
    for (int i = 0; i < stash_count; ++i) {
        if (stash[i].pages == pages &&
            stash[i].phys + (uint64_t)pages * PAGE_SIZE <= limit) {
            uint64_t phys = stash[i].phys;
            stash[i] = stash[--stash_count];
            return phys;
        }
    }
    for (int tries = 0; tries < 128; ++tries) {
        void *p = pmm_alloc(pages);
        if (!p)
            return 0;
        uint64_t phys = (uint64_t)(uintptr_t)p;
        if (phys + (uint64_t)pages * PAGE_SIZE <= limit)
            return phys;
        if (stash_count < 64) {
            stash[stash_count].phys = phys;
            stash[stash_count].pages = pages;
            ++stash_count;
        } else {
            pmm_free(p, pages);
            return 0;
        }
    }
    return 0;
}

void nvidia_free_below(uint64_t phys, uint32_t pages)
{
    if (phys && pages)
        pmm_free((void *)(uintptr_t)phys, pages);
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

/* Регистр fuse-версии подписи по движку (как в nouveau ga100_flcn_fw_signature):
   0x1 - 0x824140, 0x4 - 0x824100, 0x400 (SEC2/GSP) - 0x8241C0. */
uint32_t nvidia_read_engine_fuse(const struct nvidia_card *card,
                                 uint32_t engine_id, uint8_t ucode_id)
{
    if (!card || !card->mmio_ok || !ucode_id || ucode_id > 16)
        return 0xFFFFFFFFu;
    uint32_t base = 0;
    if (engine_id & 0x1)
        base = 0x824140u;
    else if (engine_id & 0x4)
        base = 0x824100u;
    else if (engine_id & 0x400)
        base = 0x8241C0u;
    else
        return 0xFFFFFFFFu;
    return nv_reg_at(card->bar0, base + (uint32_t)(ucode_id - 1) * 4);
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

uint32_t nvidia_read_vbios_ex(const struct nvidia_card *card, uint8_t *buf,
                              uint32_t cap, struct nvidia_rom_layout *layout)
{
    if (layout)
        memset(layout, 0, sizeof(*layout));
    if (!card || !card->mmio_ok || !buf || cap < 4)
        return 0;
    if (cap > NV_ROM_WINDOW)
        cap = NV_ROM_WINDOW;
    cap &= ~3u;
    uint32_t filled = 0;
    while (filled < cap) {
        uint32_t chunk = cap - filled;
        if (chunk > 0x10000u)
            chunk = 0x10000u;
        volatile uint8_t *prom = (volatile uint8_t *)(uintptr_t)vmm_map_mmio(
            card->bar0 + NV_PROM_BASE + filled, chunk, NV_MMIO_FLAGS);
        if (!prom)
            break;
        for (uint32_t i = 0; i < chunk; i += 4) {
            uint32_t v = nv_rd(prom, i);
            for (int k = 0; k < 4; k++)
                buf[filled + i + k] = (uint8_t)(v >> (k * 8));
        }
        filled += chunk;
        if (layout && filled >= NV_ROM_HEADER) {
            nvidia_walk_rom(buf, filled, layout);
            if (layout->complete || layout->problem)
                break;
        }
    }
    if (layout && !layout->problem && filled >= 4)
        nvidia_walk_rom(buf, filled, layout);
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

/* Гибридные ноуты: прошивка может оставить MEM-decode выключенным, а саму
   карту - в D3. Конфиг при этом читается, а BAR0 отдаёт нули ("неизвестный
   чип 0x000, память выкл" в kterm). Включаем MEM+BM и переводим карту в D0
   по PM-capability до любых чтений MMIO. В D3cold конфиг не читается
   (0xFF) - тогда просто ничего не делаем, проба честно пройдёт мимо. */
static void nvidia_power_up(device_t *dev)
{
    uint32_t cmd = pci_cfg_read32(dev->bus_num, dev->slot, dev->func,
                                  NV_PCI_COMMAND);
    if (cmd != 0xFFFFFFFFu) {
        uint32_t on = (cmd & 0xFFFF0000u) |
                      ((cmd & 0xFFFFu) | NV_COMMAND_MEMORY |
                       NV_COMMAND_BUSMASTER);
        if (on != cmd)
            pci_cfg_write32(dev->bus_num, dev->slot, dev->func, NV_PCI_COMMAND,
                            on);
    }

    uint8_t cap = pci_cfg_read8(dev->bus_num, dev->slot, dev->func,
                                NV_PCI_CAP_PTR);
    for (int i = 0; i < 48 && cap >= 0x40; ++i) {
        if (pci_cfg_read8(dev->bus_num, dev->slot, dev->func, cap) ==
            NV_PCI_CAP_PM) {
            uint32_t pmcsr = pci_cfg_read32(dev->bus_num, dev->slot, dev->func,
                                            cap + NV_PCI_PMCSR);
            if ((pmcsr & 3u) != 0)
                pci_cfg_write32(dev->bus_num, dev->slot, dev->func,
                                cap + NV_PCI_PMCSR, pmcsr & ~3u); /* D0 */
            return;
        }
        cap = pci_cfg_read8(dev->bus_num, dev->slot, dev->func, cap + 1);
    }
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
    nvidia_power_up(dev);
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

static void nv_lower_copy(char *dst, size_t cap, const char *src)
{
    size_t k = 0;
    for (; src[k] && k + 1 < cap; ++k) {
        char c = src[k];
        dst[k] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
    }
    dst[k] = 0;
}

struct drm_fb *nvidia_register_vram_fb(struct drm_device *dev, uint32_t w,
                                       uint32_t h, uint32_t pitch,
                                       uint64_t vram_offset, bool wc,
                                       bool primary)
{
    struct nvidia_card *card =
        dev ? (struct nvidia_card *)dev->driver_data : NULL;
    if (!dev || !card)
        return NULL;
    void *virt = nvidia_vram_map(card, vram_offset, (uint64_t)pitch * h, wc);
    if (!virt)
        return NULL;
    return drm_fb_create_device(dev, w, h, 32, pitch, card->bar1 + vram_offset,
                                virt, primary);
}

void nvidia_gsp_register_drm_display(const struct nvidia_card *card,
                                     const struct nvidia_gsp_display *display)
{
    if (!card || !card->drm || !display || display->problem)
        return;
    struct drm_device *dev = card->drm;
    /* Один коннектор - ещё заглушка NV0 из nvidia_start: разрешаем
       регистрацию настоящих выходов (первый займёт её слот). Повторные
       вызовы после регистрации отсекаем. */
    if (dev->connector_count > 1)
        return;
    int dp_n = 0, hdmi_n = 0, other_n = 0;
    for (int i = 0; i < display->count; ++i) {
        const struct nvidia_gsp_output *o = &display->outputs[i];
        char name[16];
        const char *kind;
        int num;
        if (o->display_port) {
            kind = "DP";
            num = ++dp_n;
        } else if (o->protocol == 1 || o->protocol == 2 || o->protocol == 5) {
            kind = "HDMI";
            num = ++hdmi_n;
        } else {
            kind = "Other";
            num = ++other_n;
        }
        size_t k = 0;
        for (const char *c = kind; *c && k < sizeof(name) - 3; ++c)
            name[k++] = *c;
        name[k++] = '-';
        name[k++] = (char)('0' + num);
        name[k] = 0;
        int conn;
        if (i == 0 && dev->connector_count == 1) {
            /* Слот заглушки NV0: переиспользуем под первый выход GSP. */
            conn = 0;
            struct drm_connector_info *c = &dev->connectors[0];
            memset(c, 0, sizeof(*c));
            strncpy(c->name, name, sizeof(c->name) - 1);
            c->connected = o->connected;
            c->preferred_mode = -1;
        } else {
            conn = drm_add_connector(dev, name, o->connected);
            if (conn < 0)
                continue;
        }
        dev->connectors[conn].crtc_mask = (o->head == 0) ? 1u : 2u;
        if (o->timing.valid) {
            struct drm_mode_info mode;
            memset(&mode, 0, sizeof(mode));
            const struct nvidia_display_timing *t = &o->timing;
            mode.width = t->width;
            mode.height = t->height;
            mode.hdisplay = t->width;
            mode.hsync_start = t->width + t->h_front;
            mode.hsync_end = t->width + t->h_front + t->h_sync;
            mode.htotal = t->width + t->h_blank;
            mode.vdisplay = t->height;
            mode.vsync_start = t->height + t->v_front;
            mode.vsync_end = t->height + t->v_front + t->v_sync;
            mode.vtotal = t->height + t->v_blank;
            mode.clock = t->hz / 1000;
            uint64_t total = (uint64_t)mode.htotal * mode.vtotal;
            mode.refresh = total ? t->hz / (uint32_t)total : 0;
            if (t->hsync_negative)
                mode.flags |= 0x2;
            if (t->vsync_negative)
                mode.flags |= 0x4;
            drm_add_mode(dev, conn, &mode);
        }
    }
}

static const char *nv_run_fwsec_step(const struct nvidia_card *card,
                                     const struct nvidia_fb_layout *layout,
                                     uint64_t fb_size, nvidia_log_fn log)
{
    const uint32_t ROM_CAP = 0x100000;
    struct nvidia_state_regs regs = nvidia_read_state_regs(card);
    struct nvidia_card_state s = nvidia_decode_state(&regs);
    if (s.wpr2_set && s.wpr2_lo == layout->frts.start)
        return NULL;
    uint8_t *rom = (uint8_t *)malloc(ROM_CAP);
    if (!rom)
        return "нет памяти под VBIOS";
    struct nvidia_rom_layout rl;
    uint32_t len = nvidia_read_vbios_ex(card, rom, ROM_CAP, &rl);
    struct nvidia_fwsec_info f = nvidia_find_fwsec(rom, len, &rl);
    uint64_t vga_base = nvidia_vga_workspace_base(fb_size, &s);
    struct nvidia_fwsec_plan p =
        nvidia_plan_fwsec(rom, len, &f,
                          f.found ? nvidia_read_gsp_fuse(card, f.ucode_id) : 0,
                          fb_size, vga_base);
    if (!p.ok) {
        free(rom);
        return p.problem ? p.problem : "план FWSEC не сложился";
    }
    uint32_t total = f.imem_size + f.dmem_size;
    uint8_t *image = (uint8_t *)malloc(total);
    if (!image) {
        free(rom);
        return "нет памяти под код FWSEC";
    }
    nvidia_build_fwsec_image(rom, &f, &p, image);
    free(rom);
    struct nvidia_fwsec_run r = nvidia_run_fwsec(card, &f, &p, image, log);
    free(image);
    if (!r.ok)
        return r.problem ? r.problem : "FWSEC не отработал";
    regs = nvidia_read_state_regs(card);
    s = nvidia_decode_state(&regs);
    if (!s.wpr2_set || s.wpr2_lo != layout->frts.start)
        return "WPR2 нет или она не на месте, GSP не запускаю";
    return NULL;
}

const char *nvidia_gsp_bring_up(const struct nvidia_card *card,
                                nvidia_log_fn log)
{
    if (!card)
        return "нет карты";
    if (!nvidia_driver_supports_chip(card->chip.chipset))
        return "Эта видеокарта старше RTX 40, драйвер её пока не поднимает";
    if (!card->mmio_ok)
        return "карта не отвечает";
    if (nvidia_gsp_booted())
        return NULL;
    if (nvidia_gsp_already_running(card))
        return "GSP уже запущен, нужно выключить компьютер";

    const char *chipname = nvidia_chip_name(card->chip.chipset);
    if (!chipname)
        return "чип неизвестен, прошивки нет";
    char chip_low[32];
    nv_lower_copy(chip_low, sizeof(chip_low), chipname);

    char relpath[128];
    const char *suffixes[2] = {"/booter_load-570.144.bin",
                               "/bootloader-570.144.bin"};
    uint8_t *bufs[2] = {NULL, NULL};
    uint64_t sizes[2] = {0, 0};
    const char *pre = "firmware/nvidia/";
    for (int i = 0; i < 2; ++i) {
        size_t k = 0;
        for (const char *c = pre; *c; ++c)
            relpath[k++] = *c;
        for (const char *c = chip_low; *c; ++c)
            relpath[k++] = *c;
        for (const char *c = suffixes[i]; *c; ++c)
            relpath[k++] = *c;
        relpath[k] = 0;
        bufs[i] = nvidia_fw_load(relpath, &sizes[i]);
        if (!bufs[i]) {
            if (bufs[0])
                nvidia_fw_free(bufs[0]);
            return "Прошивка не готова: нужны файлы в firmware/nvidia";
        }
    }

    uint64_t gsp_size = 0;
    uint8_t *gsp_buf = nvidia_fw_load("firmware/nvidia/gsp-570.144.bin",
                                      &gsp_size);
    if (!gsp_buf) {
        nvidia_fw_free(bufs[0]);
        nvidia_fw_free(bufs[1]);
        return "Прошивка не готова: нет gsp-570.144.bin";
    }

    struct nvidia_state_regs regs = nvidia_read_state_regs(card);
    struct nvidia_card_state s = nvidia_decode_state(&regs);
    uint64_t fb_size = nvidia_usable_fb_bytes(card->chip.chipset, &s);
    struct nvidia_riscv_info rv =
        nvidia_parse_bootloader(bufs[1], sizes[1]);
    struct nvidia_elf_section fw;
    bool fw_ok = nvidia_find_elf_section(gsp_buf, gsp_size, ".fwimage", &fw);
    if (rv.problem || !fw_ok || fb_size < (1ull << 30)) {
        nvidia_fw_free(gsp_buf);
        nvidia_fw_free(bufs[0]);
        nvidia_fw_free(bufs[1]);
        return "файлы или память карты не разобрались";
    }
    struct nvidia_fb_layout layout =
        nvidia_compute_fb_layout(fb_size,
                                 nvidia_vga_workspace_base(fb_size, &s),
                                 rv.data_size, fw.size);
    const char *problem = nvidia_gsp_prepare(card, gsp_buf, gsp_size, bufs[0],
                                             sizes[0], bufs[1], sizes[1],
                                             &layout);
    nvidia_fw_free(gsp_buf);
    nvidia_fw_free(bufs[0]);
    nvidia_fw_free(bufs[1]);
    if (problem)
        return problem;

    nvidia_gsp_early_setup(card);
    problem = nv_run_fwsec_step(card, &layout, fb_size, log);
    if (problem)
        return problem;

    struct nvidia_gsp_run r = nvidia_gsp_boot(card, log);
    if (!r.ok)
        return r.problem ? r.problem : "GSP не запустился";
    nvidia_gsp_keep_draining();

    struct nvidia_gsp_display display = nvidia_gsp_display(card, log);
    nvidia_gsp_register_drm_display(card, &display);
    return display.problem;
}

void nvidia_gsp_autoboot_thread(void *arg)
{
    (void)arg;
    for (int i = 0; i < nvidia_card_count(); ++i) {
        struct nvidia_card *card = nvidia_card_get(i);
        if (!card || !card->mmio_ok)
            continue;
        const char *problem =
            nvidia_gsp_bring_up(card, nvidia_klog_line);
        if (problem) {
            klog_loginfo("[nvidia] GSP: %s\n\r", problem);
            continue;
        }
        klog_loginfo("[nvidia] GSP bring-up finished\n\r");
        /* Как gpuBringUp в ЫвакОС: следом попытка второго монитора. Нет тёмного
           выхода — просто одна строка в журнал, не ошибка загрузки. */
        struct nvidia_second_screen second =
            nvidia_gsp_second_screen(card, nvidia_klog_line);
        if (second.ok)
            klog_loginfo(second.cold
                             ? "[nvidia] внешний монитор %ux%u (холодная головка 0)\n\r"
                             : "[nvidia] второй монитор %ux%u\n\r",
                         second.width, second.height);
        else if (second.problem)
            klog_loginfo("[nvidia] второй монитор: %s\n\r", second.problem);
        /* CardBlit: проверяем CE-копировщик и разрешаем им презент WM.
           `gpu ce off` в kterm возвращает вывод на процессор. */
        struct nvidia_ce_test ce =
            nvidia_gsp_copy_test(card, nvidia_klog_line);
        if (ce.ok) {
            const char *err = nvidia_ce_set_present(true);
            klog_loginfo("[nvidia] CardBlit: %s\n\r",
                         err ? err : "копировщик в презенте WM");
        } else if (ce.problem) {
            klog_loginfo("[nvidia] CardBlit недоступен: %s\n\r", ce.problem);
        }
    }
    sched_thread_exit();
}

static int nvidia_drm_set_mode(struct drm_device *dev, int crtc,
                               const struct drm_mode_info *mode)
{
    struct nvidia_card *card =
        dev ? (struct nvidia_card *)dev->driver_data : NULL;
    if (!card || !mode)
        return -EINVAL;
    if (!nvidia_gsp_booted())
        return -ENODEV;
    if (crtc != 0) {
        klog_loginfo("[nvidia] modeset: crtc %d не поддержан (только 0)\n\r", crtc);
        return -EINVAL;
    }
    const char *err = nvidia_disp_prepare_memory(card, nvidia_klog_line);
    if (err) {
        klog_loginfo("[nvidia] modeset: %s\n\r", err);
        return -EIO;
    }
    uint32_t w = mode->width ? mode->width : mode->hdisplay;
    uint32_t h = mode->height ? mode->height : mode->vdisplay;
    if (!w || !h)
        return -EINVAL;

    struct nvidia_display_timing t;
    memset(&t, 0, sizeof(t));
    if (mode->htotal > w && mode->vtotal > h &&
        mode->hsync_end > mode->hsync_start && mode->vsync_end > mode->vsync_start) {
        t.width = w;
        t.height = h;
        t.h_blank = mode->htotal - w;
        t.h_front = mode->hsync_start > w ? mode->hsync_start - w : 0;
        t.h_sync = mode->hsync_end - mode->hsync_start;
        t.v_blank = mode->vtotal - h;
        t.v_front = mode->vsync_start > h ? mode->vsync_start - h : 0;
        t.v_sync = mode->vsync_end - mode->vsync_start;
        t.hz = mode->clock ? mode->clock * 1000u
                           : (uint32_t)((uint64_t)mode->htotal * mode->vtotal *
                                        (mode->refresh ? mode->refresh : 60));
        /* DRM_MODE_FLAG_NHSYNC/NVSYNC: бит взведён - полярность отрицательная */
        t.hsync_negative = (mode->flags & 2u) != 0;
        t.vsync_negative = (mode->flags & 4u) != 0;
        t.valid = t.h_blank > t.h_front && t.v_blank > t.v_front && t.hz != 0;
    } else {
        t = nvidia_reduced_timing60(w, h);
    }
    if (!t.valid) {
        klog_loginfo("[nvidia] modeset: режим %ux%u не задан таймингом\n\r", w, h);
        return -EINVAL;
    }
    err = nvidia_disp_apply_mode(card, crtc, &t, nvidia_klog_line);
    if (err) {
        klog_loginfo("[nvidia] modeset %ux%u: %s\n\r", w, h, err);
        return -EIO;
    }
    klog_loginfo("[nvidia] modeset crtc %d: %ux%u @ %u Hz\n\r",
                 crtc, w, h, (unsigned)(t.hz / 1000u));
    return 0;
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
        klog_loginfo("[nvidia] DRM device %d registered (modeset после GSP bring-up)\n\r",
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
        if (card->drm) {
            drm_unregister_device(card->drm);
            card->drm = NULL;
        }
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
