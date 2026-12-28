#ifndef DRV_RTL8168_H
#define DRV_RTL8168_H

// Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git

#include <stdint.h>
#include <stdbool.h>
#include <drv/drvm.h>
#include <lwip/netif.h>
#include <lwip/pbuf.h>

#define RTL8168_MAX_DEVICES     8
#define RTL8168_RING_SIZE       128
#define RTL8168_BUF_SIZE        2048
#define RTL8168_DATA_PAGES      ((RTL8168_RING_SIZE * RTL8168_BUF_SIZE) / 4096)

/* Аппаратный дескриптор пакета RTL8168 (16 байт) */
typedef struct __attribute__((packed)) {
    uint32_t flags;
    uint32_t vlan;
    uint64_t address;
} rtl8168_desc_t;

/* Экземпляр сетевого адаптера */
typedef struct rtl8168_dev {
    device_t *pci_dev;
    volatile uint8_t *mmio;
    uint8_t dev_id;             /* 0, 1, 2... */

    /* Независимые кольца дескрипторов и DMA-буферы */
    uint64_t rx_phys;
    uint64_t tx_phys;
    uint64_t rx_data_phys;
    uint64_t tx_data_phys;

    volatile rtl8168_desc_t *rx_ring;
    volatile rtl8168_desc_t *tx_ring;

    uint32_t rx_head;
    uint32_t tx_head;

    uint32_t phy_base;
    bool io_ok;
    bool link_up;
    uint8_t mac[6];

    /* Привязанный интерфейс lwIP */
    struct netif netif;
    struct rtl8168_dev *next;
} rtl8168_dev_t;

/* Регистрация драйвера в drvm */
void rtl8168_driver_register(void);

/* Опрос конкретного адаптера */
void rtl8168_poll(struct netif *netif);
void rtl8168_tick(struct netif *netif);

/* Глобальный опрос ВСЕХ зарегистрированных адаптеров RTL8168 */
void rtl8168_poll_all(void);
void rtl8168_tick_all(void);

/* Получение количества найденных и запущенных карт */
uint32_t rtl8168_get_device_count(void);

#endif /* DRV_RTL8168_H */