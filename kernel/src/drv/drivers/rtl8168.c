// Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git

#include "drv/drivers/rtl8168.h"
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <stb.h>
#include <limine.h>
#include <netif/etharp.h>

__attribute__((weak)) const uint8_t yvak_rtl8168h_fw[1] = { 0 };
__attribute__((weak)) const uint8_t yvak_rtl8168h_fw_end[1] = { 0 };

/* ========================================================================= */
/*                               РЕГИСТРЫ RTL8168                            */
/* ========================================================================= */

#define RTL_MAC0            0x00
#define RTL_MAC4            0x04
#define RTL_MAR0            0x08
#define RTL_EEE_LED         0x1B
#define RTL_TX_DESC         0x20
#define RTL_CHIP_CMD        0x37
#define RTL_TX_POLL         0x38
#define RTL_INTR_MASK       0x3C
#define RTL_INTR_STATUS     0x3E
#define RTL_TX_CONFIG       0x40
#define RTL_RX_CONFIG       0x44
#define RTL_CFG9346         0x50
#define RTL_CONFIG2         0x53
#define RTL_CONFIG3         0x54
#define RTL_CONFIG5         0x56
#define RTL_PHY_STATUS      0x6C
#define RTL_ERIDR           0x70
#define RTL_ERIAR           0x74
#define RTL_EPHYAR          0x80
#define RTL_OCPDR           0xB0
#define RTL_GPHY_OCP        0xB8
#define RTL_DLLPR           0xD0
#define RTL_MCU             0xD3
#define RTL_RX_MAX_SIZE     0xDA
#define RTL_CPLUS_CMD       0xE0
#define RTL_INTR_MITIGATE   0xE2
#define RTL_RX_DESC         0xE4
#define RTL_MAX_TX_PACKET   0xEC
#define RTL_MISC            0xF0
#define RTL_MISC_1          0xF2

#define DESC_OWN            (1U << 31)
#define DESC_EOR            (1U << 30)
#define DESC_FIRST          (1U << 29)
#define DESC_LAST           (1U << 28)

#define CMD_RESET           0x10
#define CMD_RX              0x08
#define CMD_TX              0x04
#define TX_POLL_NPQ         0x40

#define RXDV_GATED          (1U << 19)
#define TXCFG_EMPTY         (1U << 11)
#define TXCFG_AUTO_FIFO     (1U << 7)
#define RXTX_EMPTY          0x30
#define LINK_LIST_RDY       0x02
#define NOW_IS_OOB          0x80

#define ERI_MASK_0001       (0x1U << 12)
#define ERI_MASK_0011       (0x3U << 12)
#define ERI_MASK_1111       (0xFU << 12)

#define RX_CFG_VAL          ((1U << 15) | (1U << 14) | (7U << 8) | (1U << 11))
#define ACCEPT_BROADCAST    0x08
#define ACCEPT_MULTICAST    0x04
#define ACCEPT_MYPHYS       0x02

#define XID_8168H           0x541

/* ========================================================================= */
/*                    ПУЛ И СПИСОК АКТИВНЫХ УСТРОЙСТВ                        */
/* ========================================================================= */

static rtl8168_dev_t  s_dev_pool[RTL8168_MAX_DEVICES];
static uint32_t       s_dev_count = 0;
static rtl8168_dev_t *s_dev_list_head = NULL;

uint32_t rtl8168_get_device_count(void) {
    return s_dev_count;
}

/* ========================================================================= */
/*                          ВСПОМОГАТЕЛЬНЫЕ ФУНКЦИИ                          */
/* ========================================================================= */

static inline void *phys_to_virt(uint64_t phys) {
    uint64_t hhdm = pmm_get_hhdmoffset();
    if (!hhdm) return NULL;
    if (phys >= hhdm) return (void *)(uintptr_t)phys;
    return (void *)(uintptr_t)(hhdm + phys);
}

static inline void pause_us(uint32_t us) {
    for (uint32_t i = 0; i < us * 50; i++) {
        __asm__ volatile("pause");
    }
}

static inline void pause_ms(uint32_t ms) {
    for (uint32_t i = 0; i < ms; i++) pause_us(1000);
}

static inline uint8_t r8(rtl8168_dev_t *n, uint32_t reg) { return n->mmio[reg]; }
static inline uint16_t r16(rtl8168_dev_t *n, uint32_t reg) { return *(volatile uint16_t *)(n->mmio + reg); }
static inline uint32_t r32(rtl8168_dev_t *n, uint32_t reg) { return *(volatile uint32_t *)(n->mmio + reg); }
static inline void w8(rtl8168_dev_t *n, uint32_t reg, uint8_t v) { n->mmio[reg] = v; }
static inline void w16(rtl8168_dev_t *n, uint32_t reg, uint16_t v) { *(volatile uint16_t *)(n->mmio + reg) = v; }
static inline void w32(rtl8168_dev_t *n, uint32_t reg, uint32_t v) { *(volatile uint32_t *)(n->mmio + reg) = v; }

static bool wait_bit(rtl8168_dev_t *n, uint32_t reg, uint32_t mask, bool set) {
    for (int i = 0; i < 10000; ++i) {
        if (!!(r32(n, reg) & mask) == set) return true;
        pause_us(2);
    }
    n->io_ok = false;
    return false;
}

static void wait_mcu(rtl8168_dev_t *n, uint8_t mask) {
    for (int i = 0; i < 42 && (r8(n, RTL_MCU) & mask) != mask; ++i) pause_us(100);
}

static inline void unlock_cfg(rtl8168_dev_t *n) { w8(n, RTL_CFG9346, 0xC0); }
static inline void lock_cfg(rtl8168_dev_t *n)   { w8(n, RTL_CFG9346, 0x00); }

static inline uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t mac_read(rtl8168_dev_t *n, uint16_t reg) {
    w32(n, RTL_OCPDR, (uint32_t)reg << 15);
    return (uint16_t)r32(n, RTL_OCPDR);
}

static void mac_write(rtl8168_dev_t *n, uint16_t reg, uint16_t val) {
    w32(n, RTL_OCPDR, 0x80000000U | ((uint32_t)reg << 15) | val);
}

static void mac_mod(rtl8168_dev_t *n, uint16_t reg, uint16_t clear, uint16_t set) {
    mac_write(n, reg, (mac_read(n, reg) & ~clear) | set);
}

static uint16_t phy_read(rtl8168_dev_t *n, uint16_t reg) {
    w32(n, RTL_GPHY_OCP, (uint32_t)reg << 15);
    return wait_bit(n, RTL_GPHY_OCP, DESC_OWN, true) ? (uint16_t)r32(n, RTL_GPHY_OCP) : 0xFFFF;
}

static void phy_write(rtl8168_dev_t *n, uint16_t reg, uint16_t val) {
    w32(n, RTL_GPHY_OCP, DESC_OWN | ((uint32_t)reg << 15) | val);
    wait_bit(n, RTL_GPHY_OCP, DESC_OWN, false);
}

static uint16_t page_reg(uint16_t page, int reg) {
    return page ? (uint16_t)(page * 16 + (reg - 16) * 2) : (uint16_t)(0xA400 + reg * 2);
}

static void phy_mod(rtl8168_dev_t *n, uint16_t page, int reg, uint16_t clear, uint16_t set) {
    uint16_t a = page_reg(page, reg);
    phy_write(n, a, (phy_read(n, a) & ~clear) | set);
}

static void phy_param(rtl8168_dev_t *n, uint16_t parm, uint16_t mask, uint16_t val) {
    phy_write(n, page_reg(0xA43, 0x13), parm);
    phy_mod(n, 0xA43, 0x14, mask, val);
}

static uint16_t ephy_read(rtl8168_dev_t *n, int reg) {
    w32(n, RTL_EPHYAR, (uint32_t)(reg & 31) << 16);
    return wait_bit(n, RTL_EPHYAR, DESC_OWN, true) ? (uint16_t)r32(n, RTL_EPHYAR) : 0xFFFF;
}

static void ephy_write(rtl8168_dev_t *n, int reg, uint16_t val) {
    w32(n, RTL_EPHYAR, DESC_OWN | ((uint32_t)(reg & 31) << 16) | val);
    wait_bit(n, RTL_EPHYAR, DESC_OWN, false);
    pause_us(10);
}

static void eri_write(rtl8168_dev_t *n, uint32_t addr, uint32_t mask, uint32_t val) {
    w32(n, RTL_ERIDR, val);
    w32(n, RTL_ERIAR, 0x80000000U | mask | addr);
    wait_bit(n, RTL_ERIAR, DESC_OWN, false);
}

static uint32_t eri_read(rtl8168_dev_t *n, uint32_t addr) {
    w32(n, RTL_ERIAR, ERI_MASK_1111 | addr);
    return wait_bit(n, RTL_ERIAR, DESC_OWN, true) ? r32(n, RTL_ERIDR) : 0xFFFFFFFFU;
}

static void eri_mod(rtl8168_dev_t *n, uint32_t addr, uint32_t clear, uint32_t set) {
    eri_write(n, addr, ERI_MASK_1111, (eri_read(n, addr) & ~clear) | set);
}

static bool rtl8168_load_firmware(rtl8168_dev_t *n) {
    const uint8_t *fw = yvak_rtl8168h_fw;
    uint64_t size = 0;
    if ((uintptr_t)yvak_rtl8168h_fw_end > (uintptr_t)fw)
        size = (uint64_t)((uintptr_t)yvak_rtl8168h_fw_end - (uintptr_t)fw);

    if (size < 45 || le32(fw) != 0) return true;

    uint8_t sum = 0;
    for (uint64_t i = 0; i < size; ++i) sum += fw[i];
    if (sum != 0) return false;

    uint32_t start = le32(fw + 36);
    uint32_t count = le32(fw + 40);
    if (start > size || count > (size - start) / 4) return false;

    uint16_t data = 0;
    uint32_t reads = 0;
    bool mac = false;
    int pc = 0;

    for (int steps = 0; pc < (int)count && steps < 1000000; ++steps) {
        if (pc < 0 || !n->io_ok) return false;

        uint32_t op = le32(fw + start + pc * 4);
        uint32_t reg = (op >> 16) & 0xFFF;
        uint16_t val = (uint16_t)op;
        int next = pc + 1;

        uint16_t address = (uint16_t)(n->phy_base + (mac ? reg : (n->phy_base == 0xA400 ? reg : reg - 16) * 2));

        switch (op >> 28) {
            case 0: data = mac ? mac_read(n, address) : phy_read(n, address); ++reads; break;
            case 1: data |= val; break;
            case 2: data &= val; break;
            case 3: next = pc - (int)reg; break;
            case 4: if (val > 1) return false; mac = val; break;
            case 7: reads = 0; break;
            case 8:
            case 12:
                if ((op >> 28) == 12) val = data;
                if (reg == 31) n->phy_base = (mac || val) ? (uint32_t)val << 4 : 0xA400;
                else if (mac) mac_write(n, address, val);
                else phy_write(n, address, val);
                break;
            case 9:  if (reads == val) ++next; break;
            case 10: if (data == val) next += (int)reg; break;
            case 11: if (data != val) next += (int)reg; break;
            case 13: next += (int)reg; break;
            case 14: if (val > 1000) return false; pause_ms(val); break;
            default: return false;
        }

        if (next < 0 || next > (int)count) return false;
        pc = next;
    }

    n->phy_base = 0xA400;
    if (pc != (int)count || !n->io_ok) return false;

    for (int i = 0; i < 60; ++i) {
        if (!(phy_read(n, 0xA400) & 0x8000)) return n->io_ok;
        pause_ms(10);
    }
    return false;
}

static void hw_init_8168g(rtl8168_dev_t *n) {
    w32(n, RTL_MISC, r32(n, RTL_MISC) | RXDV_GATED);
    pause_ms(2);

    for (int i = 0; i < 42 && !(r32(n, RTL_TX_CONFIG) & TXCFG_EMPTY); ++i) pause_us(100);
    wait_mcu(n, RXTX_EMPTY);

    w8(n, RTL_CHIP_CMD, r8(n, RTL_CHIP_CMD) & ~(CMD_TX | CMD_RX));
    pause_ms(1);

    w8(n, RTL_MCU, r8(n, RTL_MCU) & ~NOW_IS_OOB);

    mac_mod(n, 0xE8DE, 1U << 14, 0); wait_mcu(n, LINK_LIST_RDY);
    mac_mod(n, 0xE8DE, 0, 1U << 15); wait_mcu(n, LINK_LIST_RDY);
}

static bool hw_reset(rtl8168_dev_t *n) {
    w8(n, RTL_CHIP_CMD, CMD_RESET);
    for (int i = 0; i < 100; ++i) {
        if (!(r8(n, RTL_CHIP_CMD) & CMD_RESET)) return true;
        pause_ms(1);
    }
    return false;
}

static bool read_mac_address(rtl8168_dev_t *n) {
    uint32_t lo = eri_read(n, 0xE0);
    uint32_t hi = eri_read(n, 0xE4);

    for (int i = 0; i < 4; ++i) n->mac[i] = (uint8_t)(lo >> (8 * i));
    n->mac[4] = (uint8_t)hi;
    n->mac[5] = (uint8_t)(hi >> 8);

    uint8_t any = 0, all = 0xFF;
    for (int i = 0; i < 6; i++) { any |= n->mac[i]; all &= n->mac[i]; }
    if (any && all != 0xFF && !(n->mac[0] & 1)) return true;

    for (int i = 0; i < 6; ++i) n->mac[i] = r8(n, RTL_MAC0 + i);

    any = 0; all = 0xFF;
    for (int i = 0; i < 6; i++) { any |= n->mac[i]; all &= n->mac[i]; }
    return (any && all != 0xFF && !(n->mac[0] & 1));
}

static void setup_phy(rtl8168_dev_t *n) {
    phy_param(n, 0x808A, 0x003F, 0x000A);
    phy_param(n, 0x0811, 0x0000, 0x0800);
    phy_mod(n, 0x0A42, 0x16, 0, 0x0002);
    phy_mod(n, 0x0A44, 0x11, 0, 1U << 11);

    mac_write(n, 0xDD02, 0x807D);
    uint16_t d1 = mac_read(n, 0xDD02), d2 = mac_read(n, 0xDD00);
    uint16_t ioffset = (uint16_t)(((d2 >> 1) & 0x7FF8) | (d2 & 0x0007) | ((d1 & 0x80) ? 0x8000 : 0));
    if (ioffset != 0xFFFF) phy_write(n, page_reg(0x0BCF, 0x16), ioffset);

    uint16_t data = phy_read(n, page_reg(0x0BCD, 0x16)) & 0x000F;
    uint16_t rlen = data > 3 ? (uint16_t)(data - 3) : 0;
    phy_write(n, page_reg(0x0BCD, 0x17), (uint16_t)(rlen | (rlen << 4) | (rlen << 8) | (rlen << 12)));

    phy_mod(n, 0x0A44, 0x11, 1U << 7, 0);
    phy_mod(n, 0x0A43, 0x10, 1U << 0, 0);
    phy_mod(n, 0x0A43, 0x10, 1U << 2, 0);
    phy_mod(n, 0x0A43, 0x11, 0, 1U << 4);
    phy_mod(n, 0, 0, 0, 0x8000);

    for (int i = 0; i < 60 && (phy_read(n, 0xA400) & 0x8000); ++i) pause_ms(10);
}

static void start_8168h(rtl8168_dev_t *n) {
    static const uint16_t EPHY[][3] = {
        {0x1E, 0x0800, 0x0001}, {0x1D, 0x0000, 0x0800}, {0x05, 0xFFFF, 0x2089},
        {0x06, 0xFFFF, 0x5881}, {0x04, 0xFFFF, 0x854A}, {0x01, 0xFFFF, 0x068B}
    };
    for (size_t i = 0; i < sizeof(EPHY)/sizeof(EPHY[0]); ++i) {
        ephy_write(n, EPHY[i][0], (uint16_t)((ephy_read(n, EPHY[i][0]) & ~EPHY[i][1]) | EPHY[i][2]));
    }

    eri_write(n, 0xC8, ERI_MASK_1111, (0x08U << 16) | 0x02);
    eri_write(n, 0xE8, ERI_MASK_1111, (0x10U << 16) | 0x06);
    eri_write(n, 0xCC, ERI_MASK_0001, 0x38);
    eri_write(n, 0xD0, ERI_MASK_0001, 0x48);

    eri_mod(n, 0xDC, 1, 0);
    eri_mod(n, 0xDC, 0, 1);
    eri_mod(n, 0xDC, 0, 0x001C);
    eri_write(n, 0x5F0, ERI_MASK_0011, 0x4F87);

    w32(n, RTL_MISC, r32(n, RTL_MISC) & ~RXDV_GATED);
    eri_write(n, 0xC0, ERI_MASK_0011, 0);
    eri_write(n, 0xB8, ERI_MASK_0011, 0);

    w8(n, RTL_EEE_LED, r8(n, RTL_EEE_LED) & ~0x07);
    eri_mod(n, 0x1B0, 0, 0x0003);
    w8(n, RTL_DLLPR, r8(n, RTL_DLLPR) & ~0x40);
    w8(n, RTL_MISC_1, r8(n, RTL_MISC_1) & ~0x40);
    w8(n, RTL_DLLPR, r8(n, RTL_DLLPR) & ~0x80);
    eri_mod(n, 0x1B0, 1U << 12, 0);
    w8(n, RTL_CONFIG3, r8(n, RTL_CONFIG3) & ~0x02);

    uint16_t saw = phy_read(n, page_reg(0x0C42, 0x13)) & 0x3FFF;
    if (saw > 0) mac_mod(n, 0xD412, 0x0FFF, (uint16_t)((16000000 / saw) & 0x0FFF));

    mac_mod(n, 0xE056, 0x00F0, 0x0070);
    mac_mod(n, 0xE052, 0x6000, 0x8008);
    mac_mod(n, 0xE0D6, 0x01FF, 0x017F);
    mac_mod(n, 0xD420, 0x0FFF, 0x047F);
    mac_write(n, 0xE63E, 0x0001); mac_write(n, 0xE63E, 0x0000);
    mac_write(n, 0xC094, 0x0000); mac_write(n, 0xC09E, 0x0000);
}

static void hw_start(rtl8168_dev_t *n) {
    unlock_cfg(n);

    mac_mod(n, 0xE092, 0x00FF, 0);
    w8(n, RTL_CONFIG2, r8(n, RTL_CONFIG2) & ~0x80);
    w8(n, RTL_CONFIG5, r8(n, RTL_CONFIG5) & ~0x01);
    w16(n, RTL_CPLUS_CMD, 0);
    mac_write(n, 0xE048, 1500 + 14 + 0x20);
    w8(n, RTL_MAX_TX_PACKET, 0x27);

    start_8168h(n);

    w16(n, RTL_INTR_MITIGATE, 0);
    mac_mod(n, 0xC0AC, 0, 0x1F80);
    w16(n, RTL_RX_MAX_SIZE, RTL8168_BUF_SIZE);

    w32(n, RTL_TX_DESC + 4, (uint32_t)(n->tx_phys >> 32));
    w32(n, RTL_TX_DESC,     (uint32_t)n->tx_phys);
    w32(n, RTL_RX_DESC + 4, (uint32_t)(n->rx_phys >> 32));
    w32(n, RTL_RX_DESC,     (uint32_t)n->rx_phys);

    lock_cfg(n);

    (void)r8(n, RTL_CHIP_CMD);
    w8(n, RTL_CHIP_CMD, CMD_TX | CMD_RX);

    w32(n, RTL_RX_CONFIG, RX_CFG_VAL);
    w32(n, RTL_TX_CONFIG, (7U << 8) | (3U << 24) | TXCFG_AUTO_FIFO);
    w32(n, RTL_RX_CONFIG, r32(n, RTL_RX_CONFIG) & ~0x30U);

    w32(n, RTL_MAR0 + 4, 0xFFFFFFFF);
    w32(n, RTL_MAR0,     0xFFFFFFFF);
    w32(n, RTL_RX_CONFIG, (r32(n, RTL_RX_CONFIG) & ~0x0FU) | ACCEPT_BROADCAST | ACCEPT_MULTICAST | ACCEPT_MYPHYS);

    w16(n, RTL_INTR_MASK, 0);
}

static void autoneg(rtl8168_dev_t *n) {
    phy_mod(n, 0, 4, 0x0DE0, 0x05E0);
    phy_mod(n, 0, 9, 0x0300, 0x0200);
    phy_mod(n, 0, 0, 0x2C00, 0x1200);
}

/* ========================================================================= */
/*                          ИНТЕГРАЦИЯ С LWIP                                */
/* ========================================================================= */

static err_t rtl8168_low_level_output(struct netif *netif, struct pbuf *p) {
    rtl8168_dev_t *n = (rtl8168_dev_t *)netif->state;

    if (!n->link_up || p->tot_len > 1518 || p->tot_len < 14) {
        return ERR_RTE;
    }

    volatile rtl8168_desc_t *d = &n->tx_ring[n->tx_head];
    if (d->flags & DESC_OWN) {
        return ERR_MEM;
    }

    uint8_t *buf = (uint8_t *)phys_to_virt(n->tx_data_phys) + n->tx_head * RTL8168_BUF_SIZE;
    pbuf_copy_partial(p, buf, p->tot_len, 0);

    uint16_t len = p->tot_len;
    if (len < 60) {
        for (int i = len; i < 60; i++) buf[i] = 0;
        len = 60;
    }

    d->vlan = 0;
    __asm__ volatile("sfence" ::: "memory");

    d->flags = DESC_OWN | DESC_FIRST | DESC_LAST |
               (n->tx_head == RTL8168_RING_SIZE - 1 ? DESC_EOR : 0) |
               (uint32_t)len;

    __asm__ volatile("sfence" ::: "memory");

    n->tx_head = (n->tx_head + 1) % RTL8168_RING_SIZE;
    w8(n, RTL_TX_POLL, TX_POLL_NPQ);
    return ERR_OK;
}

void rtl8168_poll(struct netif *netif) {
    rtl8168_dev_t *n = (rtl8168_dev_t *)netif->state;

    for (int guard = 0; guard < RTL8168_RING_SIZE; ++guard) {
        volatile rtl8168_desc_t *d = &n->rx_ring[n->rx_head];
        uint32_t flags = d->flags;

        if (flags & DESC_OWN) break;

        __asm__ volatile("lfence" ::: "memory");

        int length = (flags & 0x3FFF) - 4;
        bool valid = (flags & (DESC_FIRST | DESC_LAST)) == (DESC_FIRST | DESC_LAST) &&
                     !(flags & (1U << 21)) &&
                     length >= 14 && length <= 1514;

        if (valid) {
            uint8_t *src = (uint8_t *)phys_to_virt(n->rx_data_phys) + n->rx_head * RTL8168_BUF_SIZE;
            struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)length, PBUF_POOL);
            if (p) {
                pbuf_take(p, src, (u16_t)length);
                if (netif->input(p, netif) != ERR_OK) {
                    pbuf_free(p);
                }
            }
        }

        d->vlan = 0;
        __asm__ volatile("sfence" ::: "memory");
        d->flags = DESC_OWN | (n->rx_head == RTL8168_RING_SIZE - 1 ? DESC_EOR : 0) | RTL8168_BUF_SIZE;

        n->rx_head = (n->rx_head + 1) % RTL8168_RING_SIZE;
    }
}

void rtl8168_tick(struct netif *netif) {
    rtl8168_dev_t *n = (rtl8168_dev_t *)netif->state;
    bool current_link = (r8(n, RTL_PHY_STATUS) & 2) != 0;

    if (current_link != n->link_up) {
        n->link_up = current_link;
        if (n->link_up) {
            kprintf(0, "[rtl8168:%c%c%d] Link UP\n\r", netif->name[0], netif->name[1], netif->num);
            netif_set_link_up(netif);
        } else {
            kprintf(0, "[rtl8168:%c%c%d] Link DOWN\n\r", netif->name[0], netif->name[1], netif->num);
            netif_set_link_down(netif);
        }
    }

    w16(n, RTL_INTR_STATUS, r16(n, RTL_INTR_STATUS));
}

void rtl8168_poll_all(void) {
    for (rtl8168_dev_t *dev = s_dev_list_head; dev != NULL; dev = dev->next) {
        rtl8168_poll(&dev->netif);
    }
}

void rtl8168_tick_all(void) {
    for (rtl8168_dev_t *dev = s_dev_list_head; dev != NULL; dev = dev->next) {
        rtl8168_tick(&dev->netif);
    }
}

static err_t rtl8168_netif_init(struct netif *netif) {
    rtl8168_dev_t *n = (rtl8168_dev_t *)netif->state;

    netif->name[0] = 'e';
    netif->name[1] = 'n';
    netif->num     = n->dev_id; /* Уникальный номер: en0, en1, en2... */
    netif->output  = etharp_output;
    netif->linkoutput = rtl8168_low_level_output;
    netif->mtu     = 1500;
    netif->flags   = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_ETHERNET | NETIF_FLAG_IGMP;
    netif->hwaddr_len = 6;

    for (int i = 0; i < 6; i++) {
        netif->hwaddr[i] = n->mac[i];
    }

    return ERR_OK;
}

/* ========================================================================= */
/*                   ДИНАМИЧЕСКИЙ ЗАПУСК И РЕГИСТРАЦИЯ                       */
/* ========================================================================= */

static int rtl8168_init_device(device_t *dev) {
    if (s_dev_count >= RTL8168_MAX_DEVICES) {
        kprintf(0, "[rtl8168] Maximum device limit reached (%d).\n\r", RTL8168_MAX_DEVICES);
        return -1;
    }

    rtl8168_dev_t *n = &s_dev_pool[s_dev_count];
    memset(n, 0, sizeof(*n));
    n->dev_id = (uint8_t)s_dev_count;

    kprintf(0, "[rtl8168] Probing device #%d on PCI %02x:%02x.%x\n\r",
            n->dev_id, dev->bus_num, dev->slot, dev->func);

    if (dev->bars[2] & 0x1u) {
        kprintf(0, "[rtl8168] BAR2 is I/O port, MMIO expected. Skipping.\n\r");
        return -1;
    }

    uint64_t mmio_phys = pci_bar_address(dev, 2);
    if (!mmio_phys) return -1;

    uint32_t pci_cmd = pci_cfg_read32(dev->bus_num, dev->slot, dev->func, 0x04);
    pci_cmd |= (1U << 2) | (1U << 1);
    pci_cfg_write32(dev->bus_num, dev->slot, dev->func, 0x04, pci_cmd);

    volatile uint8_t *mmio_virt = (volatile uint8_t *)vmm_map_mmio(mmio_phys, PAGE_SIZE,
        PTE_PRESENT | PTE_WRITABLE | PTE_NX | PTE_CACHE_DISABLE | PTE_WRITE_THROUGH);
    if (!mmio_virt) {
        kprintf(0, "[rtl8168] Failed to map MMIO (0x%lx).\n\r", mmio_phys);
        return -1;
    }

    n->pci_dev = dev;
    n->mmio = mmio_virt;
    n->phy_base = 0xA400;
    n->io_ok = true;
    n->link_up = false;
    n->rx_head = 0;
    n->tx_head = 0;

    /* Проверка ревизии чипа (XID) */
    uint32_t xid = (r32(n, RTL_TX_CONFIG) >> 20) & 0xFCF;
    if ((xid & 0x7CF) != XID_8168H) {
        kprintf(0, "[rtl8168] Unsupported chip XID: 0x%03x (Expected 8168H/8111H).\n\r", xid);
        return -1;
    }

    w32(n, RTL_RX_CONFIG, RX_CFG_VAL);
    w16(n, RTL_INTR_MASK, 0);
    w16(n, RTL_INTR_STATUS, 0xFFFF);

    hw_init_8168g(n);

    if (!hw_reset(n) || !read_mac_address(n)) {
        kprintf(0, "[rtl8168] Hardware reset or MAC read failed.\n\r");
        return -1;
    }

    unlock_cfg(n);
    w32(n, RTL_MAC4, n->mac[4] | ((uint32_t)n->mac[5] << 8));
    (void)r8(n, RTL_CHIP_CMD);
    w32(n, RTL_MAC0, le32(n->mac));
    (void)r8(n, RTL_CHIP_CMD);
    lock_cfg(n);

    rtl8168_load_firmware(n);
    setup_phy(n);

    n->rx_phys = (uint64_t)(uintptr_t)pmm_alloc(1);
    n->tx_phys = (uint64_t)(uintptr_t)pmm_alloc(1);
    n->rx_data_phys = (uint64_t)(uintptr_t)pmm_alloc(RTL8168_DATA_PAGES);
    n->tx_data_phys = (uint64_t)(uintptr_t)pmm_alloc(RTL8168_DATA_PAGES);

    if (!n->rx_phys || !n->tx_phys || !n->rx_data_phys || !n->tx_data_phys) {
        if (n->rx_phys) pmm_free((void *)(uintptr_t)n->rx_phys, 1);
        if (n->tx_phys) pmm_free((void *)(uintptr_t)n->tx_phys, 1);
        if (n->rx_data_phys) pmm_free((void *)(uintptr_t)n->rx_data_phys, RTL8168_DATA_PAGES);
        if (n->tx_data_phys) pmm_free((void *)(uintptr_t)n->tx_data_phys, RTL8168_DATA_PAGES);
        kprintf(0, "[rtl8168] DMA Allocation failed.\n\r");
        return -1;
    }

    n->rx_ring = (volatile rtl8168_desc_t *)phys_to_virt(n->rx_phys);
    n->tx_ring = (volatile rtl8168_desc_t *)phys_to_virt(n->tx_phys);
    if (!n->rx_ring || !n->tx_ring ||
        !phys_to_virt(n->rx_data_phys) || !phys_to_virt(n->tx_data_phys)) {
        kprintf(0, "[rtl8168] DMA Allocation failed.\n\r");
        return -1;
    }

    for (int i = 0; i < RTL8168_RING_SIZE; ++i) {
        n->rx_ring[i].address = n->rx_data_phys + (uint64_t)i * RTL8168_BUF_SIZE;
        n->rx_ring[i].vlan = 0;
        n->rx_ring[i].flags = DESC_OWN | (i == RTL8168_RING_SIZE - 1 ? DESC_EOR : 0) | RTL8168_BUF_SIZE;

        n->tx_ring[i].address = n->tx_data_phys + (uint64_t)i * RTL8168_BUF_SIZE;
        n->tx_ring[i].vlan = 0;
        n->tx_ring[i].flags = (i == RTL8168_RING_SIZE - 1 ? DESC_EOR : 0);
    }

    __asm__ volatile("sfence" ::: "memory");

    hw_start(n);
    autoneg(n);

    /* Регистрация сетевого интерфейса в стеке lwIP */
    ip4_addr_t ipaddr, netmask, gw;
    IP4_ADDR(&ipaddr, 0, 0, 0, 0);
    IP4_ADDR(&netmask, 0, 0, 0, 0);
    IP4_ADDR(&gw, 0, 0, 0, 0);

    netif_add(&n->netif, &ipaddr, &netmask, &gw, n, rtl8168_netif_init, ethernet_input);

    if (netif_default == NULL) {
        netif_set_default(&n->netif);
    }

    netif_set_up(&n->netif);
    rtl8168_tick(&n->netif);

    /* Сохраняем контекст в устройстве и добавляем в список */
    dev->priv = n;
    dev->state = DEV_STATE_STARTED;

    n->next = s_dev_list_head;
    s_dev_list_head = n;
    s_dev_count++;

    kprintf(0, "[rtl8168] Interface 'en%d' registered. MAC: %02x:%02x:%02x:%02x:%02x:%02x\n\r",
            n->dev_id, n->mac[0], n->mac[1], n->mac[2], n->mac[3], n->mac[4], n->mac[5]);

    return 0;
}

/* ========================================================================= */
/*                    ИНТЕРФЕЙС DRIVER_OPS И DRIVER_T                        */
/* ========================================================================= */

static int rtl8168_probe(device_t *dev) {
    if (dev->vendor_id == 0x10EC && dev->product_id == 0x8168) {
        return 0; /* Подходит */
    }
    return -1;
}

static int rtl8168_start(device_t *dev) {
    return rtl8168_init_device(dev);
}

static void rtl8168_stop(device_t *dev) {
    rtl8168_dev_t *n = (rtl8168_dev_t *)dev->priv;
    if (n) {
        w16(n, RTL_INTR_MASK, 0);
        hw_reset(n);
        netif_set_down(&n->netif);
    }
    dev->state = DEV_STATE_SUSPENDED;
}

static void rtl8168_remove(device_t *dev) {
    rtl8168_dev_t *n = (rtl8168_dev_t *)dev->priv;
    if (!n)
        return;
    w16(n, RTL_INTR_MASK, 0);
    netif_set_down(&n->netif);
    netif_remove(&n->netif);
    rtl8168_dev_t **link = &s_dev_list_head;
    while (*link && *link != n)
        link = &(*link)->next;
    if (*link)
        *link = n->next;
    n->next = NULL;
    kprintf(0, "[rtl8168] Interface 'en%d' removed\n\r", n->dev_id);
}

static const struct driver_ops s_rtl8168_ops = {
    .probe  = rtl8168_probe,
    .start  = rtl8168_start,
    .stop   = rtl8168_stop,
    .remove = rtl8168_remove,
    .ioctl  = NULL
};

static driver_t s_rtl8168_driver = {
    .name       = "rtl8168",
    .vendor_id  = 0x10EC,
    .product_id = 0x8168,
    .class_code = 0x02,    /* Network Controller */
    .subclass   = 0x00,    /* Ethernet Controller */
    .prog_if    = 0x00,
    .bus        = BUS_PCI,
    .type       = DEV_TYPE_UNKNOWN,
    .ops        = &s_rtl8168_ops,
    .priv       = NULL
};

void rtl8168_driver_register(void) {
    register_driver(&s_rtl8168_driver);
}