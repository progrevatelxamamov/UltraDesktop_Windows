// Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git
#include <drv/nvidia.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <mm/malloc.h>
#include <fs/vfs.h>
#include <scheduler/scheduler.h>
#include <drv/drvf.h>
#include <string.h>
#include <klog.h>
#include <limine.h>

extern struct limine_framebuffer *boot_framebuffer(void);

struct nvidia_dp_link {
    uint32_t lanes;
    uint32_t bw;
    bool enhanced_framing;
};

uint32_t nvidia_dp_wake(const struct nvidia_card *card, uint32_t display_id,
                        nvidia_log_fn log);
void nvidia_dp_read_edid(const struct nvidia_card *card,
                         struct nvidia_gsp_output *o, nvidia_log_fn log);
const char *nvidia_dp_train(const struct nvidia_card *card, uint32_t display_id,
                            const struct nvidia_display_timing *timing,
                            struct nvidia_dp_link *link, nvidia_log_fn log);
const char *nvidia_dp_config_stream(const struct nvidia_card *card,
                                    uint32_t head, uint32_t sor,
                                    uint32_t protocol,
                                    const struct nvidia_display_timing *timing,
                                    const struct nvidia_dp_link *link,
                                    nvidia_log_fn log);

#define NV_GSP_PAGE        4096ull
#define NV_WPR_META_SIZE   256u
#define NV_MB              (1ull << 20)
#define NV_DMA_ALIGN       256ull
#define NV_GBQ_MB          (1ull << 30)

static uint64_t nv_align_down(uint64_t v, uint64_t a)
{
    return v & ~(a - 1);
}

static uint64_t nv_align_up(uint64_t v, uint64_t a)
{
    return (v + a - 1) & ~(a - 1);
}

uint64_t nvidia_fb_range_size(const struct nvidia_fb_range *r)
{
    return r->end - r->start;
}

uint64_t nvidia_wpr_heap_size(uint64_t fb_size)
{
    const uint64_t OS_SIZE = 23068672, BASE_RM = 8388608, CLIENT = 100663296,
                   PER_GB = 98304;
    const uint64_t MIN_SIZE = 88 * NV_MB, MAX_SIZE = 280 * NV_MB;
    uint64_t gigabytes = (fb_size + NV_GBQ_MB - 1) / NV_GBQ_MB;
    uint64_t size = OS_SIZE + BASE_RM + nv_align_up(CLIENT, NV_MB) +
                    nv_align_up(PER_GB * gigabytes, NV_MB);
    if (size < MIN_SIZE)
        return MIN_SIZE;
    if (size > MAX_SIZE - 1)
        return MAX_SIZE - 1;
    return size;
}

struct nvidia_fb_layout nvidia_compute_fb_layout(uint64_t fb_size,
                                                 uint64_t vga_base,
                                                 uint64_t bootloader_size,
                                                 uint64_t firmware_size)
{
    const uint64_t FRTS_ALIGN = 128ull << 10, FRTS_SIZE = NV_MB,
                   ELF_ALIGN = 64ull << 10;
    const uint64_t NON_WPR_HEAP = NV_MB;
    struct nvidia_fb_layout l;
    memset(&l, 0, sizeof(l));
    l.fb_size = fb_size;
    l.vga.start = vga_base;
    l.vga.end = fb_size;
    l.wpr_end = nv_align_down(vga_base, FRTS_ALIGN);
    l.frts.start = l.wpr_end - FRTS_SIZE;
    l.frts.end = l.frts.start + FRTS_SIZE;
    l.boot.start = nv_align_down(l.frts.start - bootloader_size, NV_GSP_PAGE);
    l.boot.end = l.boot.start + bootloader_size;
    l.elf.start = nv_align_down(l.boot.start - firmware_size, ELF_ALIGN);
    l.elf.end = l.elf.start + firmware_size;
    l.wpr_heap.start =
        nv_align_down(l.elf.start - nvidia_wpr_heap_size(fb_size), NV_MB);
    l.wpr_heap.end = nv_align_down(l.elf.start, NV_MB);
    l.wpr2.start = nv_align_down(l.wpr_heap.start - NV_WPR_META_SIZE, NV_MB);
    l.wpr2.end = l.frts.end;
    l.non_wpr_heap.start = l.wpr2.start - NON_WPR_HEAP;
    l.non_wpr_heap.end = l.wpr2.start;
    return l;
}

struct nvidia_radix3_sizes nvidia_radix3_sizes(uint64_t firmware_size)
{
    const uint64_t ENTRIES = NV_GSP_PAGE / sizeof(uint64_t);
    struct nvidia_radix3_sizes s;
    s.data_pages = (firmware_size + NV_GSP_PAGE - 1) / NV_GSP_PAGE;
    s.level2_pages = (s.data_pages + ENTRIES - 1) / ENTRIES;
    s.level1_pages = (s.level2_pages + ENTRIES - 1) / ENTRIES;
    return s;
}

static void nv_put64le(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; ++i)
        p[i] = (uint8_t)(v >> (i * 8));
}

void nvidia_build_wpr_meta(uint8_t *out,
                           const struct nvidia_wpr_meta_params *p,
                           const struct nvidia_fb_layout *l)
{
    const uint64_t MAGIC = 0xDC3AAE21371A60B3ull, REVISION = 1;
    for (uint32_t i = 0; i < NV_WPR_META_SIZE; ++i)
        out[i] = 0;
    nv_put64le(out + 0, MAGIC);
    nv_put64le(out + 8, REVISION);
    nv_put64le(out + 16, p->radix3_phys);
    nv_put64le(out + 24, p->firmware_size);
    nv_put64le(out + 32, p->bootloader_phys);
    nv_put64le(out + 40, p->bootloader_size);
    nv_put64le(out + 48, p->code_offset);
    nv_put64le(out + 56, p->data_offset);
    nv_put64le(out + 64, p->manifest_offset);
    nv_put64le(out + 72, p->signature_phys);
    nv_put64le(out + 80, p->signature_size);
    nv_put64le(out + 88, l->non_wpr_heap.start);
    nv_put64le(out + 96, l->non_wpr_heap.start);
    nv_put64le(out + 104, nvidia_fb_range_size(&l->non_wpr_heap));
    nv_put64le(out + 112, l->wpr2.start);
    nv_put64le(out + 120, l->wpr_heap.start);
    nv_put64le(out + 128, nvidia_fb_range_size(&l->wpr_heap));
    nv_put64le(out + 136, l->elf.start);
    nv_put64le(out + 144, l->boot.start);
    nv_put64le(out + 152, l->frts.start);
    nv_put64le(out + 160, nvidia_fb_range_size(&l->frts));
    nv_put64le(out + 168, l->wpr_end);
    nv_put64le(out + 176, l->fb_size);
    nv_put64le(out + 184, l->vga.start);
    nv_put64le(out + 192, nvidia_fb_range_size(&l->vga));
}

#define NV_Q_PAGE       4096u
#define NV_Q_PAGES      0x3Fu
#define NV_Q_MSGQ_SIZE  (NV_Q_PAGE * (NV_Q_PAGES + 1))
#define NV_Q_CPU_OFF    NV_Q_PAGE
#define NV_Q_GSP_OFF    (NV_Q_CPU_OFF + NV_Q_MSGQ_SIZE)
#define NV_Q_TOTAL_PAGES (1 + 2 * (NV_Q_PAGES + 1))
#define NV_Q_TOTAL_BYTES (NV_Q_TOTAL_PAGES * NV_Q_PAGE)
#define NV_Q_CMDQ_ARG   NV_Q_PAGE
#define NV_Q_STATQ_ARG  (NV_Q_MSGQ_SIZE + NV_Q_PAGE)
#define NV_Q_HEADER     80u
#define NV_Q_RPC_HEADER 32u
#define NV_Q_MAX_MSG    (NV_Q_PAGE * NV_Q_PAGES)
#define NV_Q_RX_HDR_OFF 32u
#define NV_RPC_SIGNATURE 1129337430u
#define NV_RPC_VERSION   (3u << 24)

struct nv_gsp_message {
    uint32_t function;
    uint32_t sequence;
    uint32_t result;
    uint32_t payload_size;
    const uint8_t *payload;
};

enum nv_gsp_receive { NV_RX_EMPTY, NV_RX_OK, NV_RX_BAD };

#define NV_Q_TX_WRITE   16u
#define NV_Q_RX_READ    NV_Q_RX_HDR_OFF
#define NV_Q_E_CHECKSUM 32u
#define NV_Q_E_SEQ      36u
#define NV_Q_E_COUNT    40u
#define NV_Q_R_VERSION  48u
#define NV_Q_R_SIGNATURE 52u
#define NV_Q_R_LENGTH   56u
#define NV_Q_R_FUNCTION 60u
#define NV_Q_R_RESULT   64u
#define NV_Q_R_RESULT_PRIV 68u
#define NV_Q_R_SEQUENCE 72u

static uint32_t nv_q_get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void nv_q_put32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; ++i)
        p[i] = (uint8_t)(v >> (i * 8));
}

static void nv_q_put64(uint8_t *p, uint64_t v)
{
    nv_put64le(p, v);
}

static uint32_t nv_q_get_shared(const uint8_t *p)
{
    uint32_t v = *(const volatile uint32_t *)p;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return v;
}

static void nv_q_put_shared(uint8_t *p, uint32_t v)
{
    __atomic_thread_fence(__ATOMIC_RELEASE);
    *(volatile uint32_t *)p = v;
}

static void nv_q_write_headers(uint8_t *q)
{
    const uint32_t FLAGS = 1;
    nv_q_put32(q, 0);
    nv_q_put32(q + 4, NV_Q_MSGQ_SIZE);
    nv_q_put32(q + 8, NV_Q_PAGE);
    nv_q_put32(q + 12, NV_Q_PAGES);
    nv_q_put32(q + NV_Q_TX_WRITE, 0);
    nv_q_put32(q + 20, FLAGS);
    nv_q_put32(q + 24, NV_Q_RX_HDR_OFF);
    nv_q_put32(q + 28, NV_Q_PAGE);
    nv_q_put32(q + NV_Q_RX_READ, 0);
}

static uint8_t *nv_q_slot(uint8_t *q, uint32_t page)
{
    return q + NV_Q_PAGE + page * NV_Q_PAGE;
}

static uint32_t nv_gsp_checksum(const uint8_t *d, uint32_t size)
{
    uint64_t sum = 0;
    for (uint32_t i = 0; i < size; ++i) {
        uint32_t rot = (i % 8) * 8;
        uint64_t b = d[i];
        sum ^= rot ? (b << rot) | (b >> (64 - rot)) : b;
    }
    return (uint32_t)(sum >> 32) ^ (uint32_t)sum;
}

static void nv_gsp_queues_init(uint8_t *mem, uint64_t phys)
{
    for (uint32_t i = 0; i < NV_Q_TOTAL_PAGES; ++i)
        nv_q_put64(mem + i * 8, phys + (uint64_t)i * NV_Q_PAGE);
    nv_q_write_headers(mem + NV_Q_CPU_OFF);
}

static uint32_t nv_gsp_free_pages(const uint8_t *mem)
{
    uint32_t tx = nv_q_get_shared(mem + NV_Q_CPU_OFF + NV_Q_TX_WRITE) % NV_Q_PAGES;
    uint32_t rx = nv_q_get_shared(mem + NV_Q_GSP_OFF + NV_Q_RX_READ) % NV_Q_PAGES;
    return (rx + NV_Q_PAGES - tx - 1) % NV_Q_PAGES;
}

static bool nv_gsp_send(uint8_t *mem, uint32_t seq, uint32_t function,
                        const uint8_t *payload, uint32_t size)
{
    if (size > NV_Q_MAX_MSG - NV_Q_HEADER)
        return false;
    uint32_t total = NV_Q_HEADER + size;
    uint32_t pages = (total + NV_Q_PAGE - 1) / NV_Q_PAGE;
    if (pages > nv_gsp_free_pages(mem))
        return false;
    static uint8_t message[NV_Q_MAX_MSG];
    for (uint32_t i = 0; i < pages * NV_Q_PAGE; ++i)
        message[i] = 0;
    nv_q_put32(message + NV_Q_E_SEQ, seq);
    nv_q_put32(message + NV_Q_E_COUNT, pages);
    nv_q_put32(message + NV_Q_R_VERSION, NV_RPC_VERSION);
    nv_q_put32(message + NV_Q_R_SIGNATURE, NV_RPC_SIGNATURE);
    nv_q_put32(message + NV_Q_R_LENGTH, NV_Q_RPC_HEADER + size);
    nv_q_put32(message + NV_Q_R_FUNCTION, function);
    nv_q_put32(message + NV_Q_R_RESULT, 0xFFFFFFFFu);
    nv_q_put32(message + NV_Q_R_RESULT_PRIV, 0xFFFFFFFFu);
    nv_q_put32(message + NV_Q_R_SEQUENCE, 0);
    for (uint32_t i = 0; i < size; ++i)
        message[NV_Q_HEADER + i] = payload[i];
    nv_q_put32(message + NV_Q_E_CHECKSUM, nv_gsp_checksum(message, total));

    uint8_t *q = mem + NV_Q_CPU_OFF;
    uint32_t tx = nv_q_get_shared(q + NV_Q_TX_WRITE) % NV_Q_PAGES;
    for (uint32_t p = 0; p < pages; ++p) {
        uint8_t *to = nv_q_slot(q, (tx + p) % NV_Q_PAGES);
        for (uint32_t i = 0; i < NV_Q_PAGE; ++i)
            to[i] = message[p * NV_Q_PAGE + i];
    }
    nv_q_put_shared(q + NV_Q_TX_WRITE, (tx + pages) % NV_Q_PAGES);
    return true;
}

static enum nv_gsp_receive nv_gsp_receive(uint8_t *mem, uint8_t *buf,
                                          struct nv_gsp_message *out)
{
    uint8_t *mine = mem + NV_Q_CPU_OFF;
    uint8_t *q = mem + NV_Q_GSP_OFF;
    uint32_t tx = nv_q_get_shared(q + NV_Q_TX_WRITE) % NV_Q_PAGES;
    uint32_t rx = nv_q_get_shared(mine + NV_Q_RX_READ) % NV_Q_PAGES;
    if (tx == rx)
        return NV_RX_EMPTY;
    uint32_t available = (tx + NV_Q_PAGES - rx) % NV_Q_PAGES;
    for (uint32_t i = 0; i < NV_Q_PAGE; ++i)
        buf[i] = nv_q_slot(q, rx)[i];
    uint32_t length = nv_q_get32(buf + NV_Q_R_LENGTH);
    if (length < NV_Q_RPC_HEADER ||
        length > NV_Q_MAX_MSG - NV_Q_HEADER + NV_Q_RPC_HEADER) {
        nv_q_put_shared(mine + NV_Q_RX_READ, (rx + 1) % NV_Q_PAGES);
        return NV_RX_BAD;
    }
    uint32_t total = NV_Q_HEADER + length - NV_Q_RPC_HEADER;
    uint32_t pages = (total + NV_Q_PAGE - 1) / NV_Q_PAGE;
    if (pages > available) {
        nv_q_put_shared(mine + NV_Q_RX_READ, (rx + 1) % NV_Q_PAGES);
        return NV_RX_BAD;
    }
    for (uint32_t p = 1; p < pages; ++p) {
        const uint8_t *from = nv_q_slot(q, (rx + p) % NV_Q_PAGES);
        for (uint32_t i = 0; i < NV_Q_PAGE; ++i)
            buf[p * NV_Q_PAGE + i] = from[i];
    }
    bool valid = nv_gsp_checksum(buf, total) == 0;
    out->function = nv_q_get32(buf + NV_Q_R_FUNCTION);
    out->sequence = nv_q_get32(buf + NV_Q_E_SEQ);
    out->result = nv_q_get32(buf + NV_Q_R_RESULT);
    out->payload_size = total - NV_Q_HEADER;
    out->payload = buf + NV_Q_HEADER;
    nv_q_put_shared(mine + NV_Q_RX_READ, (rx + pages) % NV_Q_PAGES);
    return valid ? NV_RX_OK : NV_RX_BAD;
}

#define NV_LIBOS_ENTRY    32u
#define NV_LIBOS_LOG_PAGES 0x10u
#define NV_RMARGS_SIZE    72u

static uint64_t nv_libos_id8(const char *name)
{
    int n = 0;
    while (name[n])
        ++n;
    uint64_t id = 0;
    for (int i = 0; i < n && i < 8; ++i)
        id |= (uint64_t)(uint8_t)name[n - 1 - i] << (i * 8);
    return id;
}

static void nv_libos_entry(uint8_t *page, int index, const char *name,
                           uint64_t phys, uint64_t size)
{
    const uint8_t CONTIGUOUS = 1, SYSMEM = 1;
    uint8_t *e = page + index * NV_LIBOS_ENTRY;
    nv_q_put64(e, nv_libos_id8(name));
    nv_q_put64(e + 8, phys);
    nv_q_put64(e + 16, size);
    e[24] = CONTIGUOUS;
    e[25] = SYSMEM;
}

static void nv_log_buffer_init(uint8_t *log, uint64_t phys)
{
    for (uint32_t i = 0; i < NV_LIBOS_LOG_PAGES; ++i)
        nv_q_put64(log + 8 + i * 8, phys + (uint64_t)i * NV_Q_PAGE);
}

static void nv_build_rm_args(uint8_t *out, uint64_t queues_phys)
{
    const int STACK_FLAG = 48;
    for (uint32_t i = 0; i < NV_RMARGS_SIZE; ++i)
        out[i] = 0;
    nv_q_put64(out, queues_phys);
    nv_q_put32(out + 8, NV_Q_TOTAL_PAGES);
    nv_q_put64(out + 16, NV_Q_CMDQ_ARG);
    nv_q_put64(out + 24, NV_Q_STATQ_ARG);
    out[STACK_FLAG] = 1;
}

#define NV_RPC_GET_STATIC_INFO 65u
#define NV_RPC_SET_SYSTEM_INFO 72u
#define NV_RPC_SET_REGISTRY    73u
#define NV_EVENT_INIT_DONE     4097u
#define NV_EVENT_RUN_SEQUENCER 4098u
#define NV_SYSTEM_INFO_SIZE    928u
#define NV_STATIC_INFO_SIZE    1656u
#define NV_GSP_NAME_OFFSET     1260u
#define NV_GSP_NAME_SIZE       64u
#define NV_REGISTRY_CAP        256u

struct nv_system_info_params {
    uint64_t bar0, bar1, bar3;
    uint32_t bus_device_func, pci_id, pci_sub_id, pci_revision;
};

static void nv_build_system_info(uint8_t *out,
                                 const struct nv_system_info_params *p)
{
    const uint64_t MAX_USER_VA = (1ull << 47) - 4096;
    const uint32_t PCI_MIRROR_BASE = 0x88000, PCI_MIRROR_SIZE = 0x1000;
    for (uint32_t i = 0; i < NV_SYSTEM_INFO_SIZE; ++i)
        out[i] = 0;
    nv_q_put64(out, p->bar0);
    nv_q_put64(out + 8, p->bar1);
    nv_q_put64(out + 16, p->bar3);
    nv_q_put32(out + 32, p->bus_device_func);
    nv_q_put64(out + 72, MAX_USER_VA);
    nv_q_put32(out + 80, PCI_MIRROR_BASE);
    nv_q_put32(out + 84, PCI_MIRROR_SIZE);
    nv_q_put32(out + 88, p->pci_id);
    nv_q_put32(out + 92, p->pci_sub_id);
    nv_q_put32(out + 96, p->pci_revision);
}

static uint32_t nv_build_registry(uint8_t *out, uint32_t cap)
{
    static const char *const KEYS[] = {"RMSecBusResetEnable",
                                       "RMForcePcieConfigSave",
                                       "RMDevidCheckIgnore"};
    const uint32_t COUNT = 3, TABLE = 8, ENTRY = 16, TYPE_DWORD = 1,
                   ENABLED = 1;
    uint32_t strings = TABLE + COUNT * ENTRY, at = strings;
    for (uint32_t k = 0; k < COUNT; ++k) {
        for (const char *c = KEYS[k]; ; ++c) {
            ++at;
            if (!*c)
                break;
        }
    }
    if (at > cap)
        return 0;
    for (uint32_t i = 0; i < at; ++i)
        out[i] = 0;
    nv_q_put32(out, at - TABLE);
    nv_q_put32(out + 4, COUNT);
    at = strings;
    for (uint32_t k = 0; k < COUNT; ++k) {
        uint8_t *e = out + TABLE + k * ENTRY;
        nv_q_put32(e, at);
        e[4] = TYPE_DWORD;
        nv_q_put32(e + 8, ENABLED);
        for (const char *c = KEYS[k]; ; ++c) {
            out[at++] = (uint8_t)*c;
            if (!*c)
                break;
        }
    }
    return at;
}

enum nv_seq_op {
    NV_SEQ_REG_WRITE,
    NV_SEQ_REG_MODIFY,
    NV_SEQ_REG_POLL,
    NV_SEQ_DELAY_US,
    NV_SEQ_REG_STORE,
    NV_SEQ_CORE_RESET,
    NV_SEQ_CORE_START,
    NV_SEQ_CORE_WAIT_HALT,
    NV_SEQ_CORE_RESUME
};

struct nv_seq_cmd {
    uint32_t op, addr, mask, val, timeout_us, size;
};

static bool nv_gsp_seq_parse(const uint8_t *d, uint32_t len, uint32_t at,
                             struct nv_seq_cmd *c)
{
    static const uint8_t WORDS[] = {2, 3, 5, 1, 2, 0, 0, 0, 0};
    if (at > len || len - at < 4)
        return false;
    uint32_t op = nv_q_get32(d + at);
    if (op > NV_SEQ_CORE_RESUME)
        return false;
    uint32_t size = 4 + WORDS[op] * 4u;
    if (len - at < size)
        return false;
    const uint8_t *p = d + at + 4;
    memset(c, 0, sizeof(*c));
    c->op = op;
    c->size = size;
    switch (op) {
    case NV_SEQ_REG_WRITE:
        c->addr = nv_q_get32(p);
        c->val = nv_q_get32(p + 4);
        break;
    case NV_SEQ_REG_MODIFY:
        c->addr = nv_q_get32(p);
        c->mask = nv_q_get32(p + 4);
        c->val = nv_q_get32(p + 8);
        break;
    case NV_SEQ_REG_POLL:
        c->addr = nv_q_get32(p);
        c->mask = nv_q_get32(p + 4);
        c->val = nv_q_get32(p + 8);
        c->timeout_us = nv_q_get32(p + 12);
        break;
    case NV_SEQ_DELAY_US:
        c->val = nv_q_get32(p);
        break;
    case NV_SEQ_REG_STORE:
        c->addr = nv_q_get32(p);
        break;
    default:
        break;
    }
    return true;
}

struct nv_seq_program {
    const uint8_t *data;
    uint32_t size;
};

static bool nv_gsp_seq_program(const struct nv_gsp_message *m,
                               struct nv_seq_program *out)
{
    const uint32_t HEADER = 40;
    if (m->payload_size < HEADER)
        return false;
    uint64_t bytes = (uint64_t)nv_q_get32(m->payload + 4) * 4;
    uint32_t available = m->payload_size - HEADER;
    out->data = m->payload + HEADER;
    out->size = bytes < available ? (uint32_t)bytes : available;
    return true;
}

static bool nv_gsp_name_of(const struct nv_gsp_message *m, char *out)
{
    if (m->payload_size < NV_GSP_NAME_OFFSET + NV_GSP_NAME_SIZE)
        return false;
    const uint8_t *s = m->payload + NV_GSP_NAME_OFFSET;
    uint32_t n = 0;
    while (n < NV_GSP_NAME_SIZE - 1 && s[n] >= 0x20 && s[n] < 0x7F) {
        out[n] = (char)s[n];
        ++n;
    }
    out[n] = 0;
    return n > 0;
}

#define NV_RPC_RM_FREE        10u
#define NV_RPC_RM_CONTROL     76u
#define NV_RPC_RM_ALLOC       103u
#define NV_RM_ALLOC_PARAMS_MAX 512u
#define NV_RM_ALLOC_HEADER    32u
#define NV_RM_CONTROL_HEADER  24u
#define NV_RM_CLIENT          0xC1D00001u
#define NV_RM_DEVICE          0xDE1D0000u
#define NV_RM_SUBDEVICE       0x5D1D0000u
#define NV_RM_DISP            0x00730000u
#define NV_CLASS_ROOT         0u
#define NV_CLASS_DEVICE       0x80u
#define NV_CLASS_SUBDEVICE    0x2080u
#define NV_CLASS_DISPLAY_COMMON 0x73u
#define NV_ROOT_PARAMS_SIZE   108u
#define NV_DEVICE_PARAMS_SIZE 56u
#define NV_SUBDEVICE_PARAMS_SIZE 4u

#define NV_DISP_GET_NUM_HEADS     0x730102u
#define NV_DISP_GET_SUPPORTED     0x730107u
#define NV_DISP_GET_CONNECT_STATE 0x730108u
#define NV_DISP_GET_ACTIVE        0x73010Cu
#define NV_DISP_GET_EDID          0x730245u
#define NV_DISP_GET_CONNECTOR     0x730250u
#define NV_DISP_GET_HEAD_MASK     0x730287u
#define NV_DISP_OR_GET_INFO       0x73028Bu
#define NV_DISP_NUM_HEADS_SIZE    12u
#define NV_DISP_HEAD_MASK_SIZE    8u
#define NV_DISP_SUPPORTED_SIZE    12u
#define NV_DISP_CONNECT_SIZE      16u
#define NV_DISP_ACTIVE_SIZE       16u
#define NV_DISP_CONNECTOR_SIZE    72u
#define NV_DISP_OR_INFO_SIZE      56u
#define NV_EDID_MAX               2048u
#define NV_DISP_EDID_HEADER       16u
#define NV_DISP_EDID_SIZE         (NV_DISP_EDID_HEADER + NV_EDID_MAX)
#define NV_RM_PARAMS_MAX          4096u
#define NV_RM_BUFFER_SIZE         (NV_RM_CONTROL_HEADER + NV_RM_PARAMS_MAX)

#define NV_OR_TMDS_A 1u
#define NV_OR_TMDS_B 2u
#define NV_OR_DP_A   8u
#define NV_OR_DP_B   9u

static uint32_t nv_build_rm_alloc(uint8_t *out, uint32_t cap, uint32_t parent,
                                  uint32_t object, uint32_t cls,
                                  const uint8_t *params, uint32_t size)
{
    if (size > cap || cap - size < NV_RM_ALLOC_HEADER)
        return 0;
    for (uint32_t i = 0; i < NV_RM_ALLOC_HEADER; ++i)
        out[i] = 0;
    nv_q_put32(out, NV_RM_CLIENT);
    nv_q_put32(out + 4, parent);
    nv_q_put32(out + 8, object);
    nv_q_put32(out + 12, cls);
    nv_q_put32(out + 20, size);
    for (uint32_t i = 0; i < size; ++i)
        out[NV_RM_ALLOC_HEADER + i] = params[i];
    return NV_RM_ALLOC_HEADER + size;
}

static uint32_t nv_build_rm_control(uint8_t *out, uint32_t cap, uint32_t client,
                                    uint32_t object, uint32_t command,
                                    const uint8_t *params, uint32_t size)
{
    if (size > cap || cap - size < NV_RM_CONTROL_HEADER)
        return 0;
    for (uint32_t i = 0; i < NV_RM_CONTROL_HEADER; ++i)
        out[i] = 0;
    nv_q_put32(out, client);
    nv_q_put32(out + 4, object);
    nv_q_put32(out + 8, command);
    nv_q_put32(out + 16, size);
    for (uint32_t i = 0; i < size; ++i)
        out[NV_RM_CONTROL_HEADER + i] = params[i];
    return NV_RM_CONTROL_HEADER + size;
}

static void nv_build_root_params(uint8_t *out)
{
    for (uint32_t i = 0; i < NV_ROOT_PARAMS_SIZE; ++i)
        out[i] = 0;
    nv_q_put32(out, NV_RM_CLIENT);
    nv_q_put32(out + 4, 0xFFFFFFFFu);
}

static void nv_build_device_params(uint8_t *out)
{
    for (uint32_t i = 0; i < NV_DEVICE_PARAMS_SIZE; ++i)
        out[i] = 0;
    nv_q_put32(out + 4, NV_RM_CLIENT);
}

static bool nv_rm_alloc_status(const struct nv_gsp_message *m,
                               uint32_t *status)
{
    if (m->payload_size < NV_RM_ALLOC_HEADER)
        return false;
    *status = nv_q_get32(m->payload + 16);
    return true;
}

static bool nv_rm_control_reply(const struct nv_gsp_message *m,
                                uint32_t *status, const uint8_t **params,
                                uint32_t *size)
{
    if (m->payload_size < NV_RM_CONTROL_HEADER)
        return false;
    *status = nv_q_get32(m->payload + 12);
    uint32_t available = m->payload_size - NV_RM_CONTROL_HEADER;
    uint32_t claimed = nv_q_get32(m->payload + 16);
    *size = claimed < available ? claimed : available;
    *params = m->payload + NV_RM_CONTROL_HEADER;
    return true;
}

#define NV_SYSMEM_FLUSH_LO   0x100C10u
#define NV_SYSMEM_FLUSH_HI   0x100C40u
#define NV_GSP_QUEUE_HEAD    0x110C00u
#define NV_FALCON_IRQSCLR    0x4u
#define NV_IRQ_SWGEN0        (1u << 6)
#define NV_BOOT_STAGE_3_REG  0x1180F8u
#define NV_BOOT_STAGE_3_HANDOFF (1u << 26)
#define NV_RISCV_ACTIVE      (1u << 7)
#define NV_BAR1_BLOCK        0xB80F40u
#define NV_BAR1_STATUS       0xB80F50u
#define NV_BAR1_BUSY         0xCu
#define NV_BAR0_SIZE         0x1000000u
#define NV_SEQ_POLL_DEFAULT_US 4000000u
#define NV_PCI_REVISION      0x08u
#define NV_PCI_SUBSYSTEM     0x2Cu
#define NV_PCI_ID_DEVICE_SHIFT 16u
#define NV_MAX_LOGGED_FRAMES 48u
#define NV_EVENT_OS_ERROR      0x1006u
#define NV_EVENT_RC_TRIGGERED  0x1004u
#define NV_EVENT_MMU_FAULT     0x1005u
#define NV_DP_EDID_RETRY_MS    300u
#define NV_HALT_MS             2000
#define NV_SEQUENCER_MS        10000
#define NV_INIT_DONE_MS        10000
#define NV_NAME_MS             5000
#define NV_RELOAD_MS           2000
#define NV_RM_REPLY_MS         5000

struct nv_block {
    uint8_t *ptr;
    uint64_t phys;
};

#define NV_IMG_BLOCK_PAGES 1024u
#define NV_IMG_BLOCK_BYTES (NV_IMG_BLOCK_PAGES * NV_GSP_PAGE)
#define NV_IMG_MAX_BLOCKS  64u

struct nv_scatter {
    uint64_t base[NV_IMG_MAX_BLOCKS];
    uint32_t blocks;
    uint64_t size;
};

struct nv_gsp_state {
    bool ready;
    bool started;
    bool booted;
    bool rm_open;
    struct nv_block flush;
    struct nv_block queues;
    struct nv_block libos;
    struct nv_block log_init;
    struct nv_block log_intr;
    struct nv_block log_rm;
    struct nv_block rm_args;
    struct nv_block wpr_meta;
    struct nv_scatter image;
    struct nv_block level0;
    struct nv_block level1;
    struct nv_block level2;
    struct nv_block signature;
    uint64_t signature_size;
    struct nv_block bootloader;
    struct nv_block booter;
    uint8_t *rx;
    struct nvidia_falcon_load booter_load;
    uint32_t app_version;
    uint32_t seq;
    uint32_t messages;
    uint32_t bar1_block;
    struct nvidia_gsp_handles internal;
} nv_g;

static struct nvidia_gsp_rc_event nv_last_rc;

static uint8_t *nv_phys2virt(uint64_t phys)
{
    return (uint8_t *)(uintptr_t)(phys + pmm_get_hhdmoffset());
}

static struct nv_block nv_alloc_block(uint64_t bytes)
{
    struct nv_block b;
    memset(&b, 0, sizeof(b));
    uint64_t pages = (bytes + NV_GSP_PAGE - 1) / NV_GSP_PAGE;
    void *mem = pmm_alloc((size_t)pages);
    if (!mem)
        return b;
    b.phys = (uint64_t)(uintptr_t)mem;
    b.ptr = nv_phys2virt(b.phys);
    memset(b.ptr, 0, (size_t)(pages * NV_GSP_PAGE));
    return b;
}

static struct nv_block nv_copy_block(const uint8_t *data, uint64_t size)
{
    struct nv_block b = nv_alloc_block(size);
    if (b.ptr)
        memcpy(b.ptr, data, (size_t)size);
    return b;
}

static bool nv_alloc_shared(void)
{
    uint64_t log_bytes = (uint64_t)NV_LIBOS_LOG_PAGES * NV_GSP_PAGE;
    nv_g.flush = nv_alloc_block(NV_GSP_PAGE);
    nv_g.queues = nv_alloc_block(NV_Q_TOTAL_BYTES);
    nv_g.libos = nv_alloc_block(NV_GSP_PAGE);
    nv_g.log_init = nv_alloc_block(log_bytes);
    nv_g.log_intr = nv_alloc_block(log_bytes);
    nv_g.log_rm = nv_alloc_block(log_bytes);
    nv_g.rm_args = nv_alloc_block(NV_GSP_PAGE);
    nv_g.wpr_meta = nv_alloc_block(NV_GSP_PAGE);
    nv_g.rx = (uint8_t *)malloc(NV_Q_MAX_MSG);
    return nv_g.flush.ptr && nv_g.queues.ptr && nv_g.libos.ptr &&
           nv_g.log_init.ptr && nv_g.log_intr.ptr && nv_g.log_rm.ptr &&
           nv_g.rm_args.ptr && nv_g.wpr_meta.ptr && nv_g.rx;
}

static void nv_build_shared(void)
{
    uint64_t log_bytes = (uint64_t)NV_LIBOS_LOG_PAGES * NV_GSP_PAGE;
    nv_gsp_queues_init(nv_g.queues.ptr, nv_g.queues.phys);
    nv_log_buffer_init(nv_g.log_init.ptr, nv_g.log_init.phys);
    nv_log_buffer_init(nv_g.log_intr.ptr, nv_g.log_intr.phys);
    nv_log_buffer_init(nv_g.log_rm.ptr, nv_g.log_rm.phys);
    nv_build_rm_args(nv_g.rm_args.ptr, nv_g.queues.phys);
    nv_libos_entry(nv_g.libos.ptr, 0, "LOGINIT", nv_g.log_init.phys, log_bytes);
    nv_libos_entry(nv_g.libos.ptr, 1, "LOGINTR", nv_g.log_intr.phys, log_bytes);
    nv_libos_entry(nv_g.libos.ptr, 2, "LOGRM", nv_g.log_rm.phys, log_bytes);
    nv_libos_entry(nv_g.libos.ptr, 3, "RMARGS", nv_g.rm_args.phys,
                   NV_RMARGS_SIZE);
}

static const char *nv_prepare_image(const uint8_t *gsp, uint64_t gsp_size)
{
    struct nvidia_elf_section image, sig;
    if (!nvidia_find_elf_section(gsp, gsp_size, ".fwimage", &image) ||
        !nvidia_find_elf_section(gsp, gsp_size, ".fwsignature_ad10x",
                                 &sig))
        return "в файле GSP нет образа или подписи";
    struct nvidia_radix3_sizes r = nvidia_radix3_sizes(image.size);
    /* Образ GSP обязан лежать в FB по elf.start (адрес уходит в wpr_meta):
       SEC2-booter читает и верифицирует его оттуда. Раньше образ клался
       в host-scatter, booter на нулях в FB возвращал ошибку 0x0b.
       Radix3-записи тоже указывают на страницы FB, не sysmem. */
    /* Образ GSP остается в sysmem (как в nouveau/OpenRM): SEC2-booter и
       bootloader сами копируют его в WPR2 по radix3-таблице. */
    uint64_t blocks = (image.size + NV_IMG_BLOCK_BYTES - 1) / NV_IMG_BLOCK_BYTES;
    if (blocks > NV_IMG_MAX_BLOCKS)
        return "образ GSP слишком большой";
    nv_g.image.blocks = (uint32_t)blocks;
    nv_g.image.size = image.size;
    for (uint64_t b = 0; b < blocks; ++b) {
        uint64_t off = b * NV_IMG_BLOCK_BYTES;
        uint64_t n = image.size - off;
        if (n > NV_IMG_BLOCK_BYTES)
            n = NV_IMG_BLOCK_BYTES;
        struct nv_block blk = nv_copy_block(gsp + image.offset + off, n);
        if (!blk.ptr)
            return "нет памяти под образ GSP";
        nv_g.image.base[b] = blk.phys;
    }
    nv_g.signature = nv_alloc_block(sig.size);
    nv_g.level2 = nv_alloc_block(r.level2_pages * NV_GSP_PAGE);
    nv_g.level1 = nv_alloc_block(r.level1_pages * NV_GSP_PAGE);
    nv_g.level0 = nv_alloc_block(NV_GSP_PAGE);
    if (!nv_g.signature.ptr || !nv_g.level2.ptr || !nv_g.level1.ptr ||
        !nv_g.level0.ptr)
        return "нет памяти под образ GSP";
    memcpy(nv_g.signature.ptr, gsp + sig.offset, (size_t)sig.size);
    nv_g.signature_size = sig.size;
    uint64_t *l2 = (uint64_t *)nv_g.level2.ptr;
    for (uint64_t i = 0; i < r.data_pages; ++i)
        l2[i] = nv_g.image.base[i / NV_IMG_BLOCK_PAGES] +
                (i % NV_IMG_BLOCK_PAGES) * NV_GSP_PAGE;
    uint64_t *l1 = (uint64_t *)nv_g.level1.ptr;
    for (uint64_t i = 0; i < r.level2_pages; ++i)
        l1[i] = nv_g.level2.phys + i * NV_GSP_PAGE;
    *(uint64_t *)nv_g.level0.ptr = nv_g.level1.phys;
    return NULL;
}

static const char *nv_prepare_booter(const struct nvidia_card *card,
                                     const uint8_t *booter, uint64_t booter_size)
{
    struct nvidia_booter_info b = nvidia_parse_booter(booter, booter_size);
    if (b.problem)
        return b.problem;
    /* Ampere и новее (nouveau: ga102_flcn_fw + ga100_flcn_fw_signature):
       подпись выбирается по fuse-версии движка; без fuse - последняя.
       Turing (tu102, gm200_flcn_fw_signature): производственная подпись, индекс 0. */
    const bool ga10x = card->chip.chipset >= 0x172;
    int index = 0;
    if (ga10x) {
        uint32_t reg = nvidia_read_engine_fuse(card, b.engine_mask,
                                               (uint8_t)b.ucode_id);
        uint32_t fuse_ver = 0;
        for (uint32_t r = reg; r; r >>= 1)
            ++fuse_ver;
        index = nvidia_booter_signature_index(&b, fuse_ver);
    }
    if (index < 0)
        return "в booter нет подписи под предохранитель SEC2";
    if (b.imem_offset > b.data_size || b.imem_size > b.data_size - b.imem_offset)
        return "код app booter за концом данных";

    struct nvidia_falcon_load *l = &nv_g.booter_load;
    memset(l, 0, sizeof(*l));
    uint64_t data_pad = nv_align_up(b.data_size, NV_DMA_ALIGN);
    if (ga10x) {
        /* ga102: в IMEM по адресу 0 грузится только app-код (secure), DMEM - без
           secure, вектор запуска - app[0].offset. Копия app выровнена под DMA. */
        nv_g.booter = nv_alloc_block(data_pad + b.imem_size);
        if (!nv_g.booter.ptr)
            return "нет памяти под booter";
        memcpy(nv_g.booter.ptr, booter + b.data_offset, b.data_size);
        memcpy(nv_g.booter.ptr + data_pad, booter + b.data_offset + b.imem_offset,
               b.imem_size);
        l->imem_src = (uint32_t)data_pad;
        l->imem_dst = 0;
        l->imem_size = b.imem_size;
        l->boot_vec = b.imem_offset;
        l->dmem_secure = false;
    } else {
        /* tu102: раскладка с nmem (код ОС) - см. комментарий ниже. */
        if (b.nmem_offset + nv_align_up(b.nmem_size, NV_DMA_ALIGN) > b.imem_offset)
            return "код ОС booter перекрывает app-код";
        uint64_t imem_src = data_pad + nv_align_up(b.nmem_size, NV_DMA_ALIGN);
        nv_g.booter = nv_alloc_block(imem_src + b.imem_size);
        if (!nv_g.booter.ptr)
            return "нет памяти под booter";
        memcpy(nv_g.booter.ptr, booter + b.data_offset, b.data_size);
        memcpy(nv_g.booter.ptr + data_pad, booter + b.data_offset, b.nmem_size);
        memcpy(nv_g.booter.ptr + imem_src,
               booter + b.data_offset + b.nmem_size, b.imem_size);
        l->nmem_src = (uint32_t)data_pad;
        l->nmem_dst = b.nmem_offset;
        l->nmem_size = b.nmem_size;
        l->imem_src = (uint32_t)imem_src;
        l->imem_dst = b.imem_offset;
        l->imem_size = b.imem_size;
        l->boot_vec = b.nmem_offset;
        l->dmem_secure = true;
    }
    memcpy(nv_g.booter.ptr + b.patch_location,
           booter + b.signature_offset + (uint64_t)index * b.signature_size,
           b.signature_size);
    l->phys = nv_g.booter.phys;
    l->dmem_src = b.dmem_offset;
    l->dmem_size = b.dmem_size;
    l->pkc_offset = b.pkc_data_offset;
    l->engine_mask = b.engine_mask;
    l->ucode_id = b.ucode_id;
    return NULL;
}

static const char *nv_prepare_bootloader(const uint8_t *bootloader,
                                         uint64_t bootloader_size,
                                         const struct nvidia_fb_layout *layout)
{
    struct nvidia_riscv_info v =
        nvidia_parse_bootloader(bootloader, bootloader_size);
    if (v.problem)
        return v.problem;
    nv_g.bootloader = nv_copy_block(bootloader + v.data_offset, v.data_size);
    if (!nv_g.bootloader.ptr)
        return "нет памяти под загрузчик";
    nv_g.app_version = v.app_version;
    struct nvidia_wpr_meta_params p;
    memset(&p, 0, sizeof(p));
    p.radix3_phys = nv_g.level0.phys;
    p.firmware_size = nvidia_fb_range_size(&layout->elf);
    p.bootloader_phys = nv_g.bootloader.phys;
    p.bootloader_size = v.data_size;
    p.code_offset = v.monitor_code_offset;
    p.data_offset = v.monitor_data_offset;
    p.manifest_offset = v.manifest_offset;
    p.signature_phys = nv_g.signature.phys;
    p.signature_size = nv_g.signature_size;
    nvidia_build_wpr_meta(nv_g.wpr_meta.ptr, &p, layout);
    return NULL;
}

static void nv_log_line(nvidia_log_fn log, const char *s)
{
    if (log)
        log(s);
}

static const char *nv_send_rpc(const struct nvidia_card *card, uint32_t function,
                               const uint8_t *payload, uint32_t size)
{
    if (!nv_gsp_send(nv_g.queues.ptr, nv_g.seq, function, payload, size))
        return "очередь команд GSP полна";
    ++nv_g.seq;
    nvidia_reg_write(card->bar0, NV_GSP_QUEUE_HEAD, 0);
    return NULL;
}

void nvidia_gsp_log_value(nvidia_log_fn log, const char *text, uint64_t value)
{
    static const char HEX[] = "0123456789abcdef";
    char line[96];
    int k = 0;
    for (const char *c = text; *c && k < 70; ++c)
        line[k++] = *c;
    line[k++] = ' ';
    bool started = false;
    for (int shift = 60; shift >= 0; shift -= 4) {
        uint32_t digit = (uint32_t)(value >> shift) & 15;
        started = started || digit || !shift;
        if (started)
            line[k++] = HEX[digit];
    }
    line[k] = 0;
    nv_log_line(log, line);
}

#define nv_log_value(log, text, value) \
    nvidia_gsp_log_value((log), (text), (uint64_t)(value))

static void nv_log_os_error(const struct nv_gsp_message *m, nvidia_log_fn log)
{
    const uint32_t TEXT = 12, TEXT_MAX = 200;
    if (m->payload_size < TEXT)
        return;
    nv_log_value(log, "ошибка GSP, Xid", nv_q_get32(m->payload));
    char line[TEXT_MAX + 1];
    uint32_t n = 0;
    while (n < TEXT_MAX && TEXT + n < m->payload_size &&
           m->payload[TEXT + n] >= 0x20 && m->payload[TEXT + n] < 0x7F) {
        line[n] = (char)m->payload[TEXT + n];
        ++n;
    }
    line[n] = 0;
    if (n)
        nv_log_line(log, line);
}

static void nv_note_rc(const struct nv_gsp_message *m, nvidia_log_fn log)
{
    const uint32_t SIZE = 40;
    if (m->payload_size < SIZE)
        return;
    struct nvidia_gsp_rc_event e;
    memset(&e, 0, sizeof(e));
    e.seen = true;
    e.engine = nv_q_get32(m->payload);
    e.chid = nv_q_get32(m->payload + 4);
    e.level = nv_q_get32(m->payload + 12);
    e.type = nv_q_get32(m->payload + 16);
    e.fault_addr = ((uint64_t)nv_q_get32(m->payload + 32) << 32) |
                   nv_q_get32(m->payload + 28);
    e.fault_type = nv_q_get32(m->payload + 36);
    e.count = nv_last_rc.count + 1;
    nv_last_rc = e;
    nv_log_value(log, "RC: канал упал, движок", e.engine);
    nv_log_value(log, "RC: номер канала", e.chid);
    nv_log_value(log, "RC: тип ошибки (Xid)", e.type);
    if (e.fault_addr || e.fault_type) {
        nv_log_value(log, "RC: адрес промаха MMU", e.fault_addr);
        nv_log_value(log, "RC: вид промаха MMU", e.fault_type);
    }
}

static void nv_note_message(const struct nv_gsp_message *m, nvidia_log_fn log)
{
    ++nv_g.messages;
    if (m->function == NV_EVENT_OS_ERROR)
        nv_log_os_error(m, log);
    if (m->function == NV_EVENT_RC_TRIGGERED)
        nv_note_rc(m, log);
    if (m->function == NV_EVENT_MMU_FAULT)
        nv_log_line(log, "GSP: промах MMU в очереди");
    if (nv_g.messages <= NV_MAX_LOGGED_FRAMES)
        nv_log_value(log, "сообщение GSP", m->function);
}

static volatile int nv_queue_users = 0;
static volatile bool nv_queue_background = false;

static void nv_queue_acquire(void)
{
    __atomic_add_fetch(&nv_queue_users, 1, __ATOMIC_SEQ_CST);
    while (nv_queue_background)
        sched_yield();
}

static void nv_queue_release(void)
{
    __atomic_sub_fetch(&nv_queue_users, 1, __ATOMIC_SEQ_CST);
}

static volatile bool nv_rpc_busy = false;

static void nv_rpc_acquire(void)
{
    while (__atomic_exchange_n(&nv_rpc_busy, true, __ATOMIC_ACQUIRE))
        sched_yield();
}

static void nv_rpc_release(void)
{
    __atomic_store_n(&nv_rpc_busy, false, __ATOMIC_RELEASE);
}

static void nv_log_to_klog(const char *line)
{
    klog_loginfo("[nvidia] %s\n\r", line);
}

static void nv_drain_thread(void *arg)
{
    (void)arg;
    const uint32_t PERIOD_MS = 200;
    for (;;) {
        sched_sleep_ms(PERIOD_MS);
        nv_queue_background = true;
        struct nv_gsp_message m;
        while (!nv_queue_users &&
               nv_gsp_receive(nv_g.queues.ptr, nv_g.rx, &m) != NV_RX_EMPTY)
            nv_note_message(&m, nv_log_to_klog);
        nv_queue_background = false;
    }
}

static bool nv_wait_message(uint32_t function, int ms,
                            struct nv_gsp_message *out, nvidia_log_fn log)
{
    nv_queue_acquire();
    bool complained = false;
    bool ok = false;
    for (int i = 0; i <= ms; ++i) {
        enum nv_gsp_receive got = nv_gsp_receive(nv_g.queues.ptr, nv_g.rx, out);
        if (got == NV_RX_EMPTY) {
            sched_sleep_ms(1);
            continue;
        }
        if (got == NV_RX_BAD) {
            if (!complained)
                nv_log_line(log, "битое сообщение от GSP");
            complained = true;
            sched_sleep_ms(1);
            continue;
        }
        if (out->function == function) {
            ok = true;
            break;
        }
        nv_note_message(out, log);
    }
    nv_queue_release();
    return ok;
}

static const char *nv_send_first_commands(const struct nvidia_card *card)
{
    const device_t *d = card->dev;
    struct nv_system_info_params s;
    memset(&s, 0, sizeof(s));
    s.bar0 = card->bar0;
    s.bar1 = card->bar1;
    s.bar3 = card->bar3;
    s.bus_device_func = ((uint32_t)d->bus_num << 8) | ((uint32_t)d->slot << 3) |
                        d->func;
    s.pci_id = ((uint32_t)d->product_id << NV_PCI_ID_DEVICE_SHIFT) |
               d->vendor_id;
    s.pci_sub_id = pci_cfg_read32(d->bus_num, d->slot, d->func, NV_PCI_SUBSYSTEM);
    s.pci_revision =
        pci_cfg_read32(d->bus_num, d->slot, d->func, NV_PCI_REVISION) & 0xFF;
    static uint8_t info[NV_SYSTEM_INFO_SIZE];
    nv_build_system_info(info, &s);
    const char *err = nv_send_rpc(card, NV_RPC_SET_SYSTEM_INFO, info,
                                  NV_SYSTEM_INFO_SIZE);
    if (err)
        return err;
    static uint8_t registry[NV_REGISTRY_CAP];
    uint32_t size = nv_build_registry(registry, NV_REGISTRY_CAP);
    return size ? nv_send_rpc(card, NV_RPC_SET_REGISTRY, registry, size)
                : "реестр не влез";
}

static bool nv_riscv_active(const struct nvidia_falcon *gsp)
{
    uint32_t v = nvidia_reg_read(gsp->bar0,
                                 gsp->base + 0x1000 + 0x388);
    return !nvidia_is_bad_read(v) && (v & NV_RISCV_ACTIVE);
}

static const char *nv_run_booter(const struct nvidia_falcon *gsp,
                                 const struct nvidia_falcon *sec2,
                                 struct nvidia_gsp_run *r, nvidia_log_fn log)
{
    nv_log_line(log, "сброс GSP");
    if (!nvidia_falcon_reset(gsp))
        return "GSP не вышел из сброса";
    /* Как в nouveau (tu102_gsp_oneinit/init): хост не запускает GSP сам.
       Адрес libos кладется в почтовые ящики GSP, а запуск делает booter. */
    nv_log_line(log, "GSP: адрес описания libos в почтовых ящиках");
    nvidia_falcon_mailboxes(gsp, (uint32_t)nv_g.libos.phys,
                            (uint32_t)(nv_g.libos.phys >> 32));
    nv_log_line(log, "сброс SEC2");
    if (!nvidia_falcon_reset(sec2))
        return "SEC2 не вышел из сброса";
    nv_log_line(log, "загрузка booter");
    if (!nvidia_falcon_load(sec2, &nv_g.booter_load))
        return "DMA на SEC2 не завершился";
    nv_log_line(log, "запуск booter");
    nvidia_falcon_mailboxes(sec2, (uint32_t)nv_g.wpr_meta.phys,
                            (uint32_t)(nv_g.wpr_meta.phys >> 32));
    nvidia_falcon_start(sec2);
    bool halted = nvidia_falcon_wait_halt(sec2, NV_HALT_MS);
    r->sec2_mailbox0 =
        nvidia_reg_read(sec2->bar0, sec2->base + NVIDIA_FALCON_MAILBOX0);
    r->sec2_mailbox1 =
        nvidia_reg_read(sec2->bar0, sec2->base + NVIDIA_FALCON_MAILBOX1);
    nv_log_value(log, "SEC2 MBOX0", r->sec2_mailbox0);
    if (!halted)
        return "booter не закончил за 2 секунды";
    if (r->sec2_mailbox0)
        return "booter вернул ошибку";
    nvidia_reg_write(gsp->bar0, gsp->base + NVIDIA_FALCON_OS, nv_g.app_version);
    return NULL;
}

struct nv_reg_wait_ctx {
    uint64_t bar0;
    uint32_t off;
    uint32_t mask;
    uint32_t want;
    bool want_clear;
};

static bool nv_reg_wait_done(void *ctx)
{
    struct nv_reg_wait_ctx *w = (struct nv_reg_wait_ctx *)ctx;
    uint32_t v = nvidia_reg_read(w->bar0, w->off);
    if (nvidia_is_bad_read(v))
        return false;
    if (w->want_clear)
        return (v & w->mask) == 0;
    return (v & w->mask) == w->want;
}

static const char *nv_core_resume(const struct nvidia_falcon *gsp,
                                  const struct nvidia_falcon *sec2,
                                  struct nvidia_gsp_run *r)
{
    if (!nvidia_falcon_reset(gsp))
        return "секвенсор: GSP не вышел из сброса";
    nvidia_falcon_mailboxes(gsp, (uint32_t)nv_g.libos.phys,
                            (uint32_t)(nv_g.libos.phys >> 32));
    nvidia_falcon_start(sec2);
    struct nv_reg_wait_ctx w = {gsp->bar0, NV_BOOT_STAGE_3_REG,
                                NV_BOOT_STAGE_3_HANDOFF,
                                NV_BOOT_STAGE_3_HANDOFF, false};
    if (!nvidia_wait_ms(NV_RELOAD_MS, nv_reg_wait_done, &w))
        return "секвенсор: GSP не перезапустился";
    r->sec2_mailbox0 =
        nvidia_reg_read(sec2->bar0, sec2->base + NVIDIA_FALCON_MAILBOX0);
    if (r->sec2_mailbox0)
        return "секвенсор: SEC2 вернул ошибку";
    nvidia_reg_write(gsp->bar0, gsp->base + NVIDIA_FALCON_OS, nv_g.app_version);
    return nv_riscv_active(gsp) ? NULL : "секвенсор: RISC-V не активен";
}

static const char *nv_seq_register_step(uint64_t bar0,
                                        const struct nv_seq_cmd *c)
{
    if (c->addr >= NV_BAR0_SIZE || (c->addr & 3))
        return "секвенсор: адрес мимо карты";
    if (c->op == NV_SEQ_REG_WRITE) {
        nvidia_reg_write(bar0, c->addr, c->val);
    } else if (c->op == NV_SEQ_REG_MODIFY) {
        nvidia_reg_write(bar0, c->addr,
                         (nvidia_reg_read(bar0, c->addr) & ~c->mask) | c->val);
    } else if (c->op == NV_SEQ_REG_STORE) {
        (void)nvidia_reg_read(bar0, c->addr);
    } else {
        uint32_t us = c->timeout_us ? c->timeout_us : NV_SEQ_POLL_DEFAULT_US;
        struct nv_reg_wait_ctx w = {bar0, c->addr, c->mask, c->val, false};
        if (!nvidia_wait_ms((int)(us / 1000 + 1), nv_reg_wait_done, &w))
            return "секвенсор: регистр не дождался";
    }
    return NULL;
}

static const char *nv_seq_step(const struct nvidia_falcon *gsp,
                               const struct nvidia_falcon *sec2,
                               const struct nv_seq_cmd *c,
                               struct nvidia_gsp_run *r)
{
    switch (c->op) {
    case NV_SEQ_DELAY_US:
        sched_sleep_ms((int)(c->val / 1000 + 1));
        return NULL;
    case NV_SEQ_CORE_RESET:
        if (!nvidia_falcon_reset(gsp))
            return "секвенсор: сброс не прошёл";
        nvidia_falcon_dma_reset(gsp);
        return NULL;
    case NV_SEQ_CORE_START:
        nvidia_falcon_start(gsp);
        return NULL;
    case NV_SEQ_CORE_WAIT_HALT:
        return nvidia_falcon_wait_halt(gsp, NV_HALT_MS)
                   ? NULL
                   : "секвенсор: GSP не остановился";
    case NV_SEQ_CORE_RESUME:
        return nv_core_resume(gsp, sec2, r);
    default:
        return nv_seq_register_step(gsp->bar0, c);
    }
}

static const char *nv_run_sequencer(const struct nvidia_falcon *gsp,
                                    const struct nvidia_falcon *sec2,
                                    struct nvidia_gsp_run *r,
                                    nvidia_log_fn log)
{
    struct nv_gsp_message m;
    nv_log_line(log, "жду секвенсор");
    if (!nv_wait_message(NV_EVENT_RUN_SEQUENCER, NV_SEQUENCER_MS, &m, log))
        return "секвенсор не пришёл";
    struct nv_seq_program p;
    if (!nv_gsp_seq_program(&m, &p))
        return "секвенсор короткий";
    nv_log_value(log, "байт в секвенсоре", p.size);
    uint32_t at = 0;
    while (at < p.size) {
        struct nv_seq_cmd c;
        if (!nv_gsp_seq_parse(p.data, p.size, at, &c)) {
            nv_log_value(log, "битый шаг по смещению", at);
            return "секвенсор: битый шаг";
        }
        if (c.op >= NV_SEQ_CORE_RESET)
            nv_log_value(log, "шаг", c.op);
        const char *serr = nv_seq_step(gsp, sec2, &c, r);
        if (serr)
            return serr;
        at += c.size;
    }
    nv_log_line(log, "секвенсор закончен");
    return NULL;
}

static const char *nv_ask_name(const struct nvidia_card *card,
                               struct nvidia_gsp_run *r, nvidia_log_fn log)
{
    struct nv_gsp_message m;
    nv_log_line(log, "жду GSP_INIT_DONE");
    if (!nv_wait_message(NV_EVENT_INIT_DONE, NV_INIT_DONE_MS, &m, log))
        return "GSP не закончил запуск";
    nv_log_line(log, "спрашиваю имя карты");
    static uint8_t request[NV_STATIC_INFO_SIZE];
    const char *err = nv_send_rpc(card, NV_RPC_GET_STATIC_INFO, request,
                                  NV_STATIC_INFO_SIZE);
    if (err)
        return err;
    if (!nv_wait_message(NV_RPC_GET_STATIC_INFO, NV_NAME_MS, &m, log))
        return "GSP не ответил на запрос имени";
    nv_log_value(log, "результат запроса", m.result);
    const uint32_t INTERNAL_HANDLES = 1600;
    if (m.payload_size >= INTERNAL_HANDLES + 12) {
        nv_g.internal.client = nv_q_get32(m.payload + INTERNAL_HANDLES);
        nv_g.internal.device = nv_q_get32(m.payload + INTERNAL_HANDLES + 4);
        nv_g.internal.subdevice = nv_q_get32(m.payload + INTERNAL_HANDLES + 8);
    }
    return nv_gsp_name_of(&m, r->name) ? NULL : "имя карты не прочиталось";
}

static void nv_restore_bar1(const struct nvidia_card *card, nvidia_log_fn log)
{
    const int WAIT_MS = 100;
    uint64_t bar0 = card->bar0;
    uint32_t now = nvidia_reg_read(bar0, NV_BAR1_BLOCK);
    if (now == nv_g.bar1_block)
        return;
    nv_log_value(log, "BAR1 после GSP", now);
    nvidia_reg_write(bar0, NV_BAR1_BLOCK, nv_g.bar1_block);
    struct nv_reg_wait_ctx w = {bar0, NV_BAR1_STATUS, NV_BAR1_BUSY, 0, true};
    bool idle = nvidia_wait_ms(WAIT_MS, nv_reg_wait_done, &w);
    nv_log_value(log, "BAR1 вернул", nvidia_reg_read(bar0, NV_BAR1_BLOCK));
    if (!idle)
        nv_log_line(log, "BAR1 занят дольше 100 мс");
}

static const char *nv_boot_steps(const struct nvidia_card *card,
                                 const struct nvidia_falcon *gsp,
                                 const struct nvidia_falcon *sec2,
                                 struct nvidia_gsp_run *r, nvidia_log_fn log)
{
    nv_log_line(log, "первые команды в очередь");
    const char *err = nv_send_first_commands(card);
    if (err)
        return err;
    err = nv_run_booter(gsp, sec2, r, log);
    if (err)
        return err;
    err = nv_run_sequencer(gsp, sec2, r, log);
    if (err)
        return err;
    return nv_ask_name(card, r, log);
}

const char *nvidia_gsp_prepare(const struct nvidia_card *card, const uint8_t *gsp_buf,
                               uint64_t gsp_size, const uint8_t *booter,
                               uint64_t booter_size,
                               const uint8_t *bootloader,
                               uint64_t bootloader_size,
                               const struct nvidia_fb_layout *layout)
{
    (void)card;
    if (nv_g.ready)
        return NULL;
    if (!nv_alloc_shared())
        return "нет памяти под очереди GSP";
    nv_build_shared();
    const char *err = nv_prepare_image(gsp_buf, gsp_size);
    if (err)
        return err;
    err = nv_prepare_booter(card, booter, booter_size);
    if (err)
        return err;
    err = nv_prepare_bootloader(bootloader, bootloader_size, layout);
    if (err)
        return err;
    nv_g.ready = true;
    return NULL;
}

bool nvidia_gsp_already_running(const struct nvidia_card *card)
{
    struct nvidia_falcon gsp = {card->bar0, NVIDIA_FALCON_GSP_BASE};
    uint32_t cpuctl = nvidia_reg_read(gsp.bar0, gsp.base + 0x1000 + 0x388);
    return nv_g.started || (!nvidia_is_bad_read(cpuctl) && (cpuctl & NV_RISCV_ACTIVE));
}

void nvidia_gsp_early_setup(const struct nvidia_card *card)
{
    nvidia_pci_enable_bus_master(card);
    nvidia_reg_write(card->bar0, NV_SYSMEM_FLUSH_HI,
                     (uint32_t)(nv_g.flush.phys >> 40));
    nvidia_reg_write(card->bar0, NV_SYSMEM_FLUSH_LO,
                     (uint32_t)(nv_g.flush.phys >> 8));
    nvidia_reg_write(card->bar0, NVIDIA_FALCON_GSP_BASE + NV_FALCON_IRQSCLR,
                     NV_IRQ_SWGEN0);
    nv_g.bar1_block = nvidia_reg_read(card->bar0, NV_BAR1_BLOCK);
}

struct nvidia_gsp_run nvidia_gsp_boot(const struct nvidia_card *card,
                                      nvidia_log_fn log)
{
    struct nvidia_gsp_run r;
    memset(&r, 0, sizeof(r));
    if (!nv_g.ready) {
        r.problem = "GSP не подготовлен";
        return r;
    }
    if (nv_g.started) {
        r.problem = "GSP уже запускался, нужно выключить питание";
        return r;
    }
    nv_g.started = true;
    struct nvidia_falcon gsp = {card->bar0, NVIDIA_FALCON_GSP_BASE};
    struct nvidia_falcon sec2 = {card->bar0, NVIDIA_FALCON_SEC2_BASE};
    r.problem = nv_boot_steps(card, &gsp, &sec2, &r, log);
    r.ok = !r.problem;
    nv_restore_bar1(card, log);
    nv_g.booted = r.ok;
    r.gsp_mailbox0 =
        nvidia_reg_read(gsp.bar0, gsp.base + NVIDIA_FALCON_MAILBOX0);
    r.riscv_cpuctl = nvidia_reg_read(gsp.bar0, gsp.base + 0x1000 + 0x388);
    r.boot_stage3 = nvidia_reg_read(card->bar0, NV_BOOT_STAGE_3_REG);
    r.messages = nv_g.messages;
    klog_loginfo("[nvidia] GSP %s, SEC2 %08x, RISC-V %08x, сообщений %u\n\r",
                 r.ok ? "запущен" : "не запустился", r.sec2_mailbox0,
                 r.riscv_cpuctl, r.messages);
    return r;
}

bool nvidia_gsp_booted(void)
{
    return nv_g.booted;
}

void nvidia_gsp_watch(nvidia_log_fn log)
{
    const int SECONDS = 10, TICK_MS = 1000;
    for (int s = 1; s <= SECONDS && nv_g.started; ++s) {
        struct nv_gsp_message m;
        nv_queue_acquire();
        while (nv_gsp_receive(nv_g.queues.ptr, nv_g.rx, &m) != NV_RX_EMPTY)
            nv_note_message(&m, log);
        nv_queue_release();
        nv_log_value(log, "система жива, секунда", (uint64_t)s);
        sched_sleep_ms(TICK_MS);
    }
}

void nvidia_gsp_display_probe(const struct nvidia_card *card, nvidia_log_fn log,
                              const char *stage)
{
    const uint32_t PCI_COMMAND = 0x04, BAR1_BLOCK_OLD = 0x1704;
    const uint32_t PRAMIN_WINDOW = 0x1700, PRAMIN_BASE = 0x700000,
                   PRAMIN_SHIFT = 16, PRAMIN_MASK = 0xFFFF;
    nv_log_line(log, stage);
    const device_t *d = card->dev;
    nv_log_value(log, "PCI команда",
                 pci_cfg_read32(d->bus_num, d->slot, d->func, PCI_COMMAND));
    nv_log_value(log, "BAR1 старый блок",
                 nvidia_reg_read(card->bar0, BAR1_BLOCK_OLD));
    nv_log_value(log, "BAR1 блок", nvidia_reg_read(card->bar0, NV_BAR1_BLOCK));
    struct limine_framebuffer *lfb = boot_framebuffer();
    if (!lfb || !lfb->address)
        return;
    volatile uint32_t *pixel = (volatile uint32_t *)(uintptr_t)lfb->address;
    uint64_t addr = (uint64_t)(uintptr_t)lfb->address;
    uint64_t hoff = pmm_get_hhdmoffset();
    uint64_t phys = (hoff && addr >= hoff) ? addr - hoff : addr;
    nv_log_value(log, "кадр в памяти", phys);
    if (phys < card->bar1)
        return;
    uint64_t vram = phys - card->bar1;
    uint32_t before = *pixel, marker = ~before;
    *pixel = marker;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uint32_t back = *pixel;
    uint32_t window = nvidia_reg_read(card->bar0, PRAMIN_WINDOW);
    nvidia_reg_write(card->bar0, PRAMIN_WINDOW, (uint32_t)(vram >> PRAMIN_SHIFT));
    uint32_t direct =
        nvidia_reg_read(card->bar0, PRAMIN_BASE + (uint32_t)(vram & PRAMIN_MASK));
    nvidia_reg_write(card->bar0, PRAMIN_WINDOW, window);
    *pixel = before;
    nv_log_value(log, "пиксель был", before);
    nv_log_value(log, "записал", marker);
    nv_log_value(log, "прочитал через BAR1", back);
    nv_log_value(log, "прочитал через PRAMIN", direct);
}

static const char *nv_rm_query(const struct nvidia_card *card, uint32_t command,
                               uint8_t *params, uint32_t size,
                               nvidia_log_fn log)
{
    uint32_t status = 0;
    const char *err = nvidia_gsp_rm_control(card, NV_RM_CLIENT, NV_RM_DISP,
                                            command, params, size, &status,
                                            log);
    if (err)
        return err;
    return status ? "GSP отказал в команде" : NULL;
}

static const char *nv_rm_open_display(const struct nvidia_card *card,
                                      nvidia_log_fn log)
{
    if (nv_g.rm_open)
        return NULL;
    uint8_t root[NV_ROOT_PARAMS_SIZE];
    uint8_t device[NV_DEVICE_PARAMS_SIZE];
    uint8_t subdevice[NV_SUBDEVICE_PARAMS_SIZE];
    memset(subdevice, 0, sizeof(subdevice));
    nv_build_root_params(root);
    nv_build_device_params(device);
    nv_log_line(log, "выделяю клиента");
    const char *err = nvidia_gsp_rm_alloc(card, NV_RM_CLIENT, NV_RM_CLIENT,
                                          NV_CLASS_ROOT, root, sizeof root,
                                          log);
    if (err)
        return err;
    nv_log_line(log, "выделяю устройство");
    err = nvidia_gsp_rm_alloc(card, NV_RM_CLIENT, NV_RM_DEVICE,
                              NV_CLASS_DEVICE, device, sizeof device, log);
    if (err)
        return err;
    err = nvidia_gsp_rm_alloc(card, NV_RM_DEVICE, NV_RM_SUBDEVICE,
                              NV_CLASS_SUBDEVICE, subdevice, sizeof subdevice,
                              log);
    if (err)
        return err;
    nv_log_line(log, "отдаю память дисплея");
    err = nvidia_disp_prepare_memory(card, log);
    if (err)
        return err;
    nv_log_line(log, "выделяю дисплей");
    err = nvidia_gsp_rm_alloc(card, NV_RM_DEVICE, NV_RM_DISP,
                              NV_CLASS_DISPLAY_COMMON, NULL, 0, log);
    if (err)
        return err;
    nv_g.rm_open = true;
    return NULL;
}

static const char *nv_read_heads(const struct nvidia_card *card,
                                 struct nvidia_gsp_display *d,
                                 nvidia_log_fn log)
{
    uint8_t p[NV_DISP_NUM_HEADS_SIZE];
    memset(p, 0, sizeof(p));
    const char *err = nv_rm_query(card, NV_DISP_GET_NUM_HEADS, p, sizeof p,
                                  log);
    if (err)
        return err;
    d->heads = nv_q_get32(p + 8);
    uint8_t m[NV_DISP_HEAD_MASK_SIZE];
    memset(m, 0, sizeof(m));
    err = nv_rm_query(card, NV_DISP_GET_HEAD_MASK, m, sizeof m, log);
    if (err)
        return err;
    d->head_mask = nv_q_get32(m + 4);
    return NULL;
}

static const char *nv_read_masks(const struct nvidia_card *card,
                                 struct nvidia_gsp_display *d,
                                 nvidia_log_fn log)
{
    uint8_t s[NV_DISP_SUPPORTED_SIZE];
    memset(s, 0, sizeof(s));
    const char *err = nv_rm_query(card, NV_DISP_GET_SUPPORTED, s, sizeof s,
                                  log);
    if (err)
        return err;
    d->supported = nv_q_get32(s + 4);
    uint8_t c[NV_DISP_CONNECT_SIZE];
    memset(c, 0, sizeof(c));
    nv_q_put32(c + 8, d->supported);
    err = nv_rm_query(card, NV_DISP_GET_CONNECT_STATE, c, sizeof c, log);
    if (err)
        return err;
    d->connected = nv_q_get32(c + 8);
    return NULL;
}

static const char *nv_read_output(const struct nvidia_card *card,
                                  struct nvidia_gsp_output *o,
                                  nvidia_log_fn log)
{
    const uint32_t OR_PROTOCOL_AT = 16, OR_LIT = 48, CONNECTOR_TYPE = 24,
                   DISPLAY_ID = 4;
    uint8_t info[NV_DISP_OR_INFO_SIZE];
    memset(info, 0, sizeof(info));
    nv_q_put32(info + DISPLAY_ID, o->display_id);
    const char *err = nv_rm_query(card, NV_DISP_OR_GET_INFO, info,
                                  sizeof info, log);
    if (err)
        return err;
    o->protocol = nv_q_get32(info + OR_PROTOCOL_AT);
    o->display_port = o->protocol == NV_OR_DP_A || o->protocol == NV_OR_DP_B;
    o->lit_by_vbios = info[OR_LIT] != 0;
    uint8_t conn[NV_DISP_CONNECTOR_SIZE];
    memset(conn, 0, sizeof(conn));
    nv_q_put32(conn + DISPLAY_ID, o->display_id);
    err = nv_rm_query(card, NV_DISP_GET_CONNECTOR, conn, sizeof conn, log);
    if (err)
        return err;
    o->connector = nv_q_get32(conn + CONNECTOR_TYPE);
    return NULL;
}

static void nv_read_edid(const struct nvidia_card *card,
                         struct nvidia_gsp_output *o, nvidia_log_fn log)
{
    const uint32_t DISPLAY_ID = 4, BUFFER_SIZE = 8;
    static uint8_t p[NV_DISP_EDID_SIZE];
    memset(p, 0, sizeof(p));
    nv_q_put32(p + DISPLAY_ID, o->display_id);
    nv_q_put32(p + BUFFER_SIZE, NV_EDID_MAX);
    uint32_t status = 0;
    if (nvidia_gsp_rm_control(card, NV_RM_CLIENT, NV_RM_DISP, NV_DISP_GET_EDID,
                              p, sizeof p, &status, log) ||
        status)
        return;
    uint32_t size = nv_q_get32(p + BUFFER_SIZE);
    struct nvidia_edid_info e = nvidia_parse_edid(
        p + NV_DISP_EDID_HEADER, size < NV_EDID_MAX ? size : NV_EDID_MAX,
        o->max_hz ? o->max_hz : NVIDIA_MAX_TMDS_HZ);
    if (!e.valid)
        return;
    o->edid_read = true;
    o->width = e.width;
    o->height = e.height;
    o->width_mm = e.width_mm;
    o->height_mm = e.height_mm;
    o->timing = e.timing;
    memcpy(o->name, e.name, sizeof o->name);
}

static void nv_read_active(const struct nvidia_card *card,
                           struct nvidia_gsp_display *d, nvidia_log_fn log)
{
    const uint32_t HEAD = 4, DISPLAY_ID = 12, MAX_HEADS = 32;
    for (uint32_t h = 0; h < d->heads && h < MAX_HEADS; ++h) {
        uint8_t p[NV_DISP_ACTIVE_SIZE];
        memset(p, 0, sizeof(p));
        nv_q_put32(p + HEAD, h);
        uint32_t status = 0;
        if (nvidia_gsp_rm_control(card, NV_RM_CLIENT, NV_RM_DISP,
                                  NV_DISP_GET_ACTIVE, p, sizeof p, &status,
                                  log) ||
            status)
            continue;
        uint32_t id = nv_q_get32(p + DISPLAY_ID);
        for (int i = 0; id && i < d->count; ++i)
            if (d->outputs[i].display_id == id)
                d->outputs[i].head = (int)h;
    }
}

static void nv_log_output(const struct nvidia_gsp_output *o, nvidia_log_fn log)
{
    char b[200];
    int k = 0;
    const char *t;
    for (t = "дисплей: выход "; *t && k < 196; ++t)
        b[k++] = *t;
    {
        uint64_t v = o->display_id;
        char dgs[20];
        int c = 0;
        do {
            dgs[c++] = "0123456789abcdef"[v % 16];
            v /= 16;
        } while (v);
        while (c && k < 196)
            b[k++] = dgs[--c];
    }
    const char *kind = o->display_port
                           ? " DP"
                           : (o->protocol == NV_OR_TMDS_A ||
                                      o->protocol == NV_OR_TMDS_B
                                  ? " HDMI/DVI"
                                  : " ?");
    for (t = kind; *t && k < 196; ++t)
        b[k++] = *t;
    if (o->connected) {
        for (t = ", подключён"; *t && k < 196; ++t)
            b[k++] = *t;
    } else {
        for (t = ", пусто"; *t && k < 196; ++t)
            b[k++] = *t;
    }
    if (o->connected) {
        if (o->head >= 0) {
            for (t = ", светится на головке "; *t && k < 196; ++t)
                b[k++] = *t;
            char dgs[20];
            int c = 0;
            uint64_t v = (uint64_t)o->head;
            do {
                dgs[c++] = "0123456789"[v % 10];
                v /= 10;
            } while (v);
            while (c && k < 196)
                b[k++] = dgs[--c];
        } else {
            for (t = ", тёмный"; *t && k < 196; ++t)
                b[k++] = *t;
        }
        if (o->edid_read) {
            for (t = ", EDID \""; *t && k < 196; ++t)
                b[k++] = *t;
            for (t = o->name; *t && k < 196; ++t)
                b[k++] = *t;
            for (t = "\" "; *t && k < 196; ++t)
                b[k++] = *t;
        } else {
            for (t = ", EDID нет"; *t && k < 196; ++t)
                b[k++] = *t;
        }
    }
    b[k] = 0;
    nv_log_line(log, b);
}

static const char *nv_read_outputs(const struct nvidia_card *card,
                                   struct nvidia_gsp_display *d,
                                   nvidia_log_fn log)
{
    const int BITS = 32;
    for (int bit = 0; bit < BITS && d->count < NVIDIA_GSP_MAX_OUTPUTS; ++bit) {
        uint32_t id = 1u << bit;
        if (!(d->supported & id))
            continue;
        struct nvidia_gsp_output *o = &d->outputs[d->count++];
        memset(o, 0, sizeof(*o));
        o->display_id = id;
        o->head = -1;
        o->connected = (d->connected & id) != 0;
        const char *oerr = nv_read_output(card, o, log);
        if (oerr)
            return oerr;
        o->max_hz = NVIDIA_MAX_TMDS_HZ;
        if (o->connected && o->display_port) {
            uint32_t cap = nvidia_dp_wake(card, o->display_id, log);
            o->max_hz = cap ? cap : NVIDIA_MAX_TMDS_HZ;
        }
        if (o->connected)
            nv_read_edid(card, o, log);
        if (o->connected && o->display_port && !o->edid_read)
            nvidia_dp_read_edid(card, o, log);
        if (o->connected && o->display_port && !o->edid_read) {
            sched_sleep_ms(NV_DP_EDID_RETRY_MS);
            nvidia_dp_read_edid(card, o, log);
        }
    }
    nv_read_active(card, d, log);
    for (int i = 0; i < d->count; ++i)
        nv_log_output(&d->outputs[i], log);
    return NULL;
}

static const char *nv_display_steps(const struct nvidia_card *card,
                                    struct nvidia_gsp_display *d,
                                    nvidia_log_fn log)
{
    const char *err = nv_rm_open_display(card, log);
    if (err)
        return err;
    nv_log_line(log, "спрашиваю выходы");
    err = nv_read_heads(card, d, log);
    if (err)
        return err;
    err = nv_read_masks(card, d, log);
    if (err)
        return err;
    nv_log_value(log, "выходы, маска", d->supported);
    nv_log_value(log, "подключены, маска", d->connected);
    return nv_read_outputs(card, d, log);
}

struct nvidia_gsp_handles nvidia_gsp_internal_handles(void)
{
    return nv_g.internal;
}

struct nvidia_gsp_rc_event nvidia_gsp_last_rc(void)
{
    return nv_last_rc;
}

void nvidia_gsp_restore_bar1(const struct nvidia_card *card, nvidia_log_fn log)
{
    nv_restore_bar1(card, log);
}

void nvidia_gsp_keep_draining(void)
{
    static bool started = false;
    if (started)
        return;
    started = true;
    sched_spawn(nv_drain_thread, NULL, 0);
}

void nvidia_gsp_drain_messages(nvidia_log_fn log)
{
    nv_queue_acquire();
    struct nv_gsp_message m;
    while (nv_gsp_receive(nv_g.queues.ptr, nv_g.rx, &m) != NV_RX_EMPTY)
        nv_note_message(&m, log);
    nv_queue_release();
}

const char *nvidia_gsp_rm_alloc(const struct nvidia_card *card, uint32_t parent,
                                uint32_t object, uint32_t cls,
                                const uint8_t *params, uint32_t size,
                                nvidia_log_fn log)
{
    nv_rpc_acquire();
    nv_queue_acquire();
    static uint8_t command[NV_RM_ALLOC_HEADER + NV_RM_ALLOC_PARAMS_MAX];
    uint32_t total = nv_build_rm_alloc(command, sizeof command, parent, object,
                                       cls, params, size);
    const char *err = NULL;
    if (!total) {
        err = "команда RM не влезла";
    } else if ((err = nv_send_rpc(card, NV_RPC_RM_ALLOC, command, total))) {
    } else {
        struct nv_gsp_message m;
        uint32_t status = 0;
        if (!nv_wait_message(NV_RPC_RM_ALLOC, NV_RM_REPLY_MS, &m, log)) {
            err = "GSP не ответил на выделение объекта";
        } else if (!nv_rm_alloc_status(&m, &status)) {
            err = "короткий ответ на выделение объекта";
        } else if (status) {
            nv_log_value(log, "RM отказал в объекте", cls);
            nv_log_value(log, "код отказа", status);
            err = "GSP отказал в объекте";
        }
    }
    nv_queue_release();
    nv_rpc_release();
    return err;
}

const char *nvidia_gsp_rm_free(const struct nvidia_card *card, uint32_t object,
                               nvidia_log_fn log)
{
    nv_rpc_acquire();
    nv_queue_acquire();
    uint8_t command[16];
    memset(command, 0, sizeof(command));
    nv_q_put32(command, NV_RM_CLIENT);
    nv_q_put32(command + 8, object);
    const char *err = nv_send_rpc(card, NV_RPC_RM_FREE, command, sizeof command);
    if (!err) {
        struct nv_gsp_message m;
        if (!nv_wait_message(NV_RPC_RM_FREE, NV_RM_REPLY_MS, &m, log)) {
            err = "GSP не ответил на освобождение";
        } else if (m.payload_size >= 16 &&
                   nv_q_get32(m.payload + 12)) {
            nv_log_value(log, "освобождение вернуло код",
                         nv_q_get32(m.payload + 12));
        }
    }
    nv_queue_release();
    nv_rpc_release();
    return err;
}

const char *nvidia_gsp_rm_control(const struct nvidia_card *card,
                                  uint32_t client, uint32_t object,
                                  uint32_t command, uint8_t *params,
                                  uint32_t size, uint32_t *status_out,
                                  nvidia_log_fn log)
{
    nv_rpc_acquire();
    nv_queue_acquire();
    static uint8_t buffer[NV_RM_BUFFER_SIZE];
    uint32_t status = 0;
    const char *err = NULL;
    uint32_t total = nv_build_rm_control(buffer, sizeof buffer, client, object,
                                         command, params, size);
    if (!total) {
        err = "команда RM не влезла";
    } else if ((err = nv_send_rpc(card, NV_RPC_RM_CONTROL, buffer, total))) {
    } else {
        struct nv_gsp_message m;
        if (!nv_wait_message(NV_RPC_RM_CONTROL, NV_RM_REPLY_MS, &m, log)) {
            err = "GSP не ответил на команду";
        } else {
            const uint8_t *reply = NULL;
            uint32_t got = 0;
            if (!nv_rm_control_reply(&m, &status, &reply, &got)) {
                err = "короткий ответ на команду";
            } else if (params) {
                memcpy(params, reply, got < size ? got : size);
                if (status) {
                    nv_log_value(log, "команда RM", command);
                    nv_log_value(log, "вернула код", status);
                }
            }
        }
    }
    if (status_out)
        *status_out = status;
    nv_queue_release();
    nv_rpc_release();
    return err;
}

#define NV_CTRL_FIFO_GET_TABLE 0x20801112u
#define NV_FIFO_PARAMS_SIZE    3212u

int nvidia_gsp_engines(const struct nvidia_card *card,
                       struct nvidia_fifo_engine *out, int cap,
                       const char **problem, nvidia_log_fn log)
{
    const int MAX_PAGES = 8;
    if (problem)
        *problem = NULL;
    if (!nv_g.booted) {
        if (problem)
            *problem = "GSP не запущен, сначала gpu gsp yes";
        return 0;
    }
    static uint8_t params[NV_FIFO_PARAMS_SIZE];
    struct nvidia_gsp_handles in = nvidia_gsp_internal_handles();
    int n = 0;
    uint32_t base = 0;
    for (int page = 0; page < MAX_PAGES && n < cap; ++page) {
        memset(params, 0, sizeof params);
        nv_q_put32(params, base);
        uint32_t status = 0;
        const char *cerr = nvidia_gsp_rm_control(card, in.client, in.subdevice,
                                                 NV_CTRL_FIFO_GET_TABLE,
                                                 params, sizeof params, &status,
                                                 log);
        if (cerr) {
            if (problem)
                *problem = cerr;
            break;
        }
        if (status) {
            if (problem)
                *problem = "GSP отказал в таблице движков";
            break;
        }
        struct nvidia_fifo_page p =
            nvidia_fifo_parse_page(params, sizeof params, base, out + n,
                                   cap - n);
        n += p.count;
        if (!p.more)
            break;
        base = p.next;
    }
    return n;
}

struct nvidia_gsp_display nvidia_gsp_display(const struct nvidia_card *card,
                                             nvidia_log_fn log)
{
    struct nvidia_gsp_display d;
    memset(&d, 0, sizeof(d));
    for (int i = 0; i < NVIDIA_GSP_MAX_OUTPUTS; ++i)
        d.outputs[i].head = -1;
    if (!nv_g.booted) {
        d.problem = "GSP не запущен, сначала gpu gsp yes";
        return d;
    }
    d.problem = nv_display_steps(card, &d, log);
    nv_restore_bar1(card, log);
    return d;
}

struct nvidia_gsp_logs nvidia_gsp_logs(void)
{
    struct nvidia_gsp_logs l;
    memset(&l, 0, sizeof(l));
    l.size = (uint64_t)NV_LIBOS_LOG_PAGES * NV_GSP_PAGE;
    l.init = nv_g.log_init.ptr;
    l.intr = nv_g.log_intr.ptr;
    l.rm = nv_g.log_rm.ptr;
    return l;
}
