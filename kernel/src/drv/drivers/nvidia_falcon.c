// Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git
#include <drv/nvidia.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <mm/malloc.h>
#include <scheduler/scheduler.h>
#include <drv/drvf.h>
#include <string.h>
#include <klog.h>

#define NV_F_RM            0x84u
#define NV_F_HWCFG2        0xF4u
#define NV_F_BOOTVEC       0x104u
#define NV_F_DMACTL        0x10Cu
#define NV_F_DMATRFBASE    0x110u
#define NV_F_DMATRFMOFFS   0x114u
#define NV_F_DMATRFCMD     0x118u
#define NV_F_DMATRFFBOFFS  0x11Cu
#define NV_F_DMATRFBASE1   0x128u
#define NV_F_CPUCTL_ALIAS  0x130u
#define NV_F_ENGINE        0x3C0u
#define NV_F_FBIF_TRANSCFG 0x600u
#define NV_F_FBIF_CTL      0x624u
#define NV_F2_MOD_SEL      0x180u
#define NV_F2_UCODE_ID     0x198u
#define NV_F2_ENGIDMASK    0x19Cu
#define NV_F2_PARAADDR     0x210u
#define NV_F2_BCR_CTRL     0x668u

#define NV_HWCFG2_RESET_READY (1u << 31)
#define NV_HWCFG2_SCRUBBING   (1u << 12)
#define NV_BCR_VALID          1u
#define NV_BCR_CORE_RISCV     (1u << 4)
#define NV_FBIF_ALLOW_PHYS    (1u << 7)
#define NV_TRANSCFG_MASK      7u
#define NV_TRANSCFG_HI_BIT    (1u << 16)  /* сбрасывается как в nouveau: mask 0x10007, val 0 */
#define NV_TRANSCFG_SYSMEM_PHYS (1u | (1u << 2))
#define NV_DMA_SIZE_256       (6u << 8)
#define NV_DMA_IMEM           (1u << 4)
#define NV_DMA_SECURE         (1u << 2)
#define NV_DMA_IDLE           (1u << 1)
#define NV_CPUCTL_START       (1u << 1)
#define NV_CPUCTL_HALTED      (1u << 4)
#define NV_CPUCTL_ALIAS_EN    (1u << 6)
#define NV_MOD_SEL_RSA3K      1u
#define NV_ENGINE_RESET       1u
#define NV_DMA_BLOCK          256u
#define NV_SCRUB_WAIT_MS      50
#define NV_CORE_WAIT_MS       10
#define NV_DMA_POLLS          2000000u

bool nvidia_wait_ms(int ms, nvidia_done_fn done, void *ctx)
{
    for (int i = 0; i <= ms; ++i) {
        if (done(ctx))
            return true;
        sched_sleep_ms(1);
    }
    return done(ctx);
}

uint64_t nvidia_now_ms(void)
{
    return sched_get_time_ns() / 1000000ull;
}

void *nvidia_vram_map(const struct nvidia_card *card, uint64_t offset,
                      uint64_t size, bool wc)
{
    uint64_t flags = wc ? (PTE_PRESENT | PTE_WRITABLE | PTE_NX | PTE_PAT)
                        : (PTE_PRESENT | PTE_WRITABLE | PTE_NX |
                           PTE_CACHE_DISABLE | PTE_WRITE_THROUGH);
    return vmm_map_mmio(card->bar1 + offset, (size_t)size, flags);
}

void nvidia_pci_enable_bus_master(const struct nvidia_card *card)
{
    if (!card || !card->dev)
        return;
    device_t *d = card->dev;
    uint32_t cmd = pci_cfg_read32(d->bus_num, d->slot, d->func, 0x04);
    pci_cfg_write32(d->bus_num, d->slot, d->func, 0x04,
                    cmd | (1u << 1) | (1u << 2));
}

static uint32_t nv_rd(const struct nvidia_falcon *f, uint32_t off)
{
    return nvidia_reg_read(f->bar0, f->base + off);
}

static void nv_wr(const struct nvidia_falcon *f, uint32_t off, uint32_t v)
{
    nvidia_reg_write(f->bar0, f->base + off, v);
}

static uint32_t nv_rd2(const struct nvidia_falcon *f, uint32_t off)
{
    return nv_rd(f, 0x1000 + off);
}

static void nv_wr2(const struct nvidia_falcon *f, uint32_t off, uint32_t v)
{
    nv_wr(f, 0x1000 + off, v);
}

struct nv_wait_ctx {
    const struct nvidia_falcon *f;
    uint32_t off;
    uint32_t mask;
    uint32_t want;
    bool bad_ok;
};

static bool nv_wait_bits(void *ctx)
{
    struct nv_wait_ctx *w = (struct nv_wait_ctx *)ctx;
    uint32_t v = nvidia_reg_read(w->f->bar0, w->f->base + w->off);
    if (!w->bad_ok && nvidia_is_bad_read_nonzero(v))
        return false;
    return (v & w->mask) == w->want;
}

static bool nv_dma_copy(const struct nvidia_falcon *f, uint64_t base,
                        uint32_t src, uint32_t target, uint32_t size,
                        uint32_t command)
{
    nv_wr(f, NV_F_DMATRFBASE, (uint32_t)(base >> 8));
    nv_wr(f, NV_F_DMATRFBASE1, (uint32_t)(base >> 40));
    for (uint32_t pos = 0; pos < size; pos += NV_DMA_BLOCK) {
        nv_wr(f, NV_F_DMATRFMOFFS, target + pos);
        nv_wr(f, NV_F_DMATRFFBOFFS, src + pos);
        nvidia_reg_write(f->bar0, f->base + NV_F_DMATRFCMD, command);
        uint32_t polls = 0;
        while (!(nvidia_reg_read(f->bar0, f->base + NV_F_DMATRFCMD) &
                 NV_DMA_IDLE)) {
            if (++polls > NV_DMA_POLLS)
                return false;
        }
    }
    return true;
}

bool nvidia_falcon_reset(const struct nvidia_falcon *f)
{
    struct nv_wait_ctx ready = {f, NV_F_HWCFG2, NV_HWCFG2_RESET_READY,
                                NV_HWCFG2_RESET_READY, false};
    nv_rd(f, NV_F_HWCFG2);
    nvidia_wait_ms(1, nv_wait_bits, &ready);
    nv_wr(f, NV_F_ENGINE, nv_rd(f, NV_F_ENGINE) | NV_ENGINE_RESET);
    sched_sleep_ms(1);
    nv_wr(f, NV_F_ENGINE, nv_rd(f, NV_F_ENGINE) & ~NV_ENGINE_RESET);
    struct nv_wait_ctx scrubbed = {f, NV_F_HWCFG2, NV_HWCFG2_SCRUBBING, 0, false};
    if (!nvidia_wait_ms(NV_SCRUB_WAIT_MS, nv_wait_bits, &scrubbed))
        return false;
    uint32_t bcr = nv_rd2(f, NV_F2_BCR_CTRL);
    if (nvidia_is_bad_read_nonzero(bcr))
        return false;
    if (bcr & NV_BCR_CORE_RISCV) {
        nv_wr2(f, NV_F2_BCR_CTRL, 0);
        struct nv_wait_ctx valid = {f, 0x1000 + NV_F2_BCR_CTRL, NV_BCR_VALID,
                                    NV_BCR_VALID, false};
        if (!nvidia_wait_ms(NV_CORE_WAIT_MS, nv_wait_bits, &valid))
            return false;
    }
    if (!nvidia_wait_ms(NV_SCRUB_WAIT_MS, nv_wait_bits, &scrubbed))
        return false;
    nv_wr(f, NV_F_RM, nvidia_reg_read(f->bar0, 0));
    return true;
}

void nvidia_falcon_dma_reset(const struct nvidia_falcon *f)
{
    nv_wr(f, NV_F_FBIF_CTL, nv_rd(f, NV_F_FBIF_CTL) | NV_FBIF_ALLOW_PHYS);
    nv_wr(f, NV_F_DMACTL, 0);
}

bool nvidia_falcon_load(const struct nvidia_falcon *f,
                        const struct nvidia_falcon_load *l)
{
    if ((l->phys | (l->phys + l->nmem_src) | (l->phys + l->imem_src) |
         (l->phys + l->dmem_src)) & (NV_DMA_BLOCK - 1))
        return false;
    nvidia_falcon_dma_reset(f);
    nv_wr(f, NV_F_FBIF_TRANSCFG,
          (nv_rd(f, NV_F_FBIF_TRANSCFG) &
           ~(NV_TRANSCFG_MASK | NV_TRANSCFG_HI_BIT)) |
              NV_TRANSCFG_SYSMEM_PHYS);
    /* Код ОС (nmem) - не secure, app-код (imem) - secure. */
    if (l->nmem_size &&
        !nv_dma_copy(f, l->phys, l->nmem_src, l->nmem_dst, l->nmem_size,
                     NV_DMA_SIZE_256 | NV_DMA_IMEM))
        return false;
    if (!nv_dma_copy(f, l->phys, l->imem_src, l->imem_dst, l->imem_size,
                     NV_DMA_SIZE_256 | NV_DMA_IMEM | NV_DMA_SECURE))
        return false;
    uint32_t dmem_command = NV_DMA_SIZE_256 | (l->dmem_secure ? NV_DMA_SECURE : 0);
    if (!nv_dma_copy(f, l->phys + l->dmem_src, 0, l->dmem_dst, l->dmem_size,
                     dmem_command))
        return false;
    nv_wr2(f, NV_F2_PARAADDR, l->pkc_offset);
    nv_wr2(f, NV_F2_ENGIDMASK, l->engine_mask);
    nv_wr2(f, NV_F2_UCODE_ID, l->ucode_id);
    nv_wr2(f, NV_F2_MOD_SEL, NV_MOD_SEL_RSA3K);
    nv_wr(f, NV_F_BOOTVEC, l->boot_vec);
    return true;
}

void nvidia_falcon_mailboxes(const struct nvidia_falcon *f, uint32_t m0,
                             uint32_t m1)
{
    nv_wr(f, NVIDIA_FALCON_MAILBOX0, m0);
    nv_wr(f, NVIDIA_FALCON_MAILBOX1, m1);
}

void nvidia_falcon_start(const struct nvidia_falcon *f)
{
    if (nv_rd(f, NVIDIA_FALCON_CPUCTL) & NV_CPUCTL_ALIAS_EN)
        nv_wr(f, NV_F_CPUCTL_ALIAS, NV_CPUCTL_START);
    else
        nv_wr(f, NVIDIA_FALCON_CPUCTL, NV_CPUCTL_START);
}

static bool nv_halted(void *ctx)
{
    struct nv_wait_ctx *w = (struct nv_wait_ctx *)ctx;
    uint32_t v = nvidia_reg_read(w->f->bar0, w->f->base + w->off);
    return !nvidia_is_bad_read(v) && (v & w->mask) == w->want;
}

bool nvidia_falcon_wait_halt(const struct nvidia_falcon *f, int ms)
{
    struct nv_wait_ctx w = {f, NVIDIA_FALCON_CPUCTL, NV_CPUCTL_HALTED,
                            NV_CPUCTL_HALTED, false};
    return nvidia_wait_ms(ms, nv_halted, &w);
}

#define NV_SCRATCH_0E    0x1438u
#define NV_WPR2_LO_REG   0x1FA824u
#define NV_WPR2_HI_REG   0x1FA828u
#define NV_RUN_WAIT_MS   2000
#define NV_FRTS_ERROR_SHIFT 16

static void nv_fwsec_log(nvidia_log_fn log, const char *s)
{
    if (log)
        log(s);
}

static void nv_collect_result(const struct nvidia_card *card,
                              struct nvidia_fwsec_run *r,
                              const struct nvidia_fwsec_plan *plan)
{
    r->mailbox0 = nvidia_reg_read(card->bar0, NVIDIA_FALCON_GSP_BASE +
                                                NVIDIA_FALCON_MAILBOX0);
    r->mailbox1 = nvidia_reg_read(card->bar0, NVIDIA_FALCON_GSP_BASE +
                                                NVIDIA_FALCON_MAILBOX1);
    r->cpuctl = nvidia_reg_read(card->bar0, NVIDIA_FALCON_GSP_BASE +
                                            NVIDIA_FALCON_CPUCTL);
    r->frts_error = nvidia_reg_read(card->bar0, NV_SCRATCH_0E) >>
                    NV_FRTS_ERROR_SHIFT;
    r->wpr2_lo = nvidia_reg_read(card->bar0, NV_WPR2_LO_REG);
    r->wpr2_hi = nvidia_reg_read(card->bar0, NV_WPR2_HI_REG);
    struct nvidia_state_regs after;
    memset(&after, 0, sizeof(after));
    after.wpr2_lo = r->wpr2_lo;
    after.wpr2_hi = r->wpr2_hi;
    struct nvidia_card_state s = nvidia_decode_state(&after);
    if (r->mailbox0)
        r->problem = "FWSEC вернул ошибку";
    else if (r->frts_error)
        r->problem = "FRTS вернул ошибку";
    else if (!s.wpr2_set)
        r->problem = "WPR2 не появилась";
    else if (s.wpr2_lo != plan->frts_addr)
        r->problem = "WPR2 не по тому адресу";
    else
        r->ok = true;
}

static struct nvidia_falcon_load nv_fwsec_load(uint64_t phys,
                                               const struct nvidia_fwsec_info *f)
{
    struct nvidia_falcon_load l;
    memset(&l, 0, sizeof(l));
    l.phys = phys;
    l.imem_dst = f->imem_phys_base;
    l.imem_size = f->imem_size;
    l.dmem_src = f->imem_size;
    l.dmem_dst = f->dmem_phys_base;
    l.dmem_size = f->dmem_size;
    l.pkc_offset = f->pkc_data_offset;
    l.engine_mask = f->engine_mask;
    l.ucode_id = f->ucode_id;
    return l;
}

struct nvidia_fwsec_run nvidia_run_fwsec(const struct nvidia_card *card,
                                         const struct nvidia_fwsec_info *f,
                                         const struct nvidia_fwsec_plan *plan,
                                         const uint8_t *image,
                                         nvidia_log_fn log)
{
    struct nvidia_fwsec_run r;
    memset(&r, 0, sizeof(r));
    uint32_t total = f->imem_size + f->dmem_size;
    uint64_t pages = (total + PAGE_SIZE - 1) / PAGE_SIZE;
    struct nvidia_state_regs regs = nvidia_read_state_regs(card);
    struct nvidia_card_state before = nvidia_decode_state(&regs);
    if (!before.gfw_done) {
        r.problem = "карта ещё не загрузилась";
        return r;
    }
    if (before.wpr2_set) {
        r.problem = "WPR2 уже есть, нужен сброс питанием";
        return r;
    }
    if (!plan->ok) {
        r.problem = plan->problem;
        return r;
    }

    void *mem = pmm_alloc((size_t)pages);
    uint64_t phys = mem ? (uint64_t)(uintptr_t)mem : 0;
    if (!phys || (phys & (NV_DMA_BLOCK - 1))) {
        r.problem = "нет памяти под код";
        return r;
    }
    uint8_t *copy = (uint8_t *)(uintptr_t)(phys + pmm_get_hhdmoffset());
    for (uint64_t i = 0; i < pages * PAGE_SIZE; ++i)
        copy[i] = i < total ? image[i] : 0;

    r.frts_error_before =
        nvidia_reg_read(card->bar0, NV_SCRATCH_0E) >> NV_FRTS_ERROR_SHIFT;
    nv_fwsec_log(log, "включаю доступ карты к памяти");
    nvidia_pci_enable_bus_master(card);
    struct nvidia_falcon gsp = {card->bar0, NVIDIA_FALCON_GSP_BASE};
    nv_fwsec_log(log, "сброс GSP");
    if (!nvidia_falcon_reset(&gsp)) {
        r.problem = "GSP не вышел из сброса";
        return r;
    }
    nv_fwsec_log(log, "загрузка кода");
    struct nvidia_falcon_load load = nv_fwsec_load(phys, f);
    if (!nvidia_falcon_load(&gsp, &load)) {
        r.problem = "DMA не завершился";
        return r;
    }
    nv_fwsec_log(log, "запуск FWSEC");
    nvidia_falcon_mailboxes(&gsp, 0,
                            nvidia_reg_read(card->bar0,
                                            NVIDIA_FALCON_GSP_BASE +
                                                NVIDIA_FALCON_MAILBOX1));
    nvidia_falcon_start(&gsp);
    bool halted = nvidia_falcon_wait_halt(&gsp, NV_RUN_WAIT_MS);
    nv_collect_result(card, &r, plan);
    if (!halted) {
        r.ok = false;
        r.problem = "FWSEC не закончил за 2 секунды";
        return r;
    }
    pmm_free((void *)(uintptr_t)phys, (size_t)pages);
    klog_loginfo("[nvidia] FWSEC mbox %08x, FRTS %x, WPR2 %08x-%08x\n\r",
                 r.mailbox0, r.frts_error, r.wpr2_lo, r.wpr2_hi);
    return r;
}
