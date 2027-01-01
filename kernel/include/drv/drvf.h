#ifndef DRVF_H
#define DRVF_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define DRV_NAME_MAX          64
#define DRV_MAX_BARS          6
#define DRV_DEVICES_MAX_COUNT 128
#define DRV_MAGIC_NUM         0xACU

enum device_type {
    DEV_TYPE_NOT_SET = 0,
    DEV_TYPE_UNKNOWN,
    DEV_TYPE_ACPI_VIRTUAL,
    DEV_TYPE_XHCI, DEV_TYPE_EHCI, DEV_TYPE_UHCI, DEV_TYPE_OHCI,
    DEV_TYPE_INTEL_HDA, DEV_TYPE_SPEAKER,
    DEV_TYPE_NVME, DEV_TYPE_AHCI,
    DEV_TYPE_RTL8192EU,
};

enum driver_type {
    NO_DRIVER = 0, DRIVER_UNKNOW, DRIVER_KEYBOARD, DRIVER_MOUSE, DRIVER_DISK, DRIVER_NET, DRIVER_SOUND, 
};

enum device_bus   { BUS_NOT_SET=0, BUS_UNKNOWN, BUS_PCI, BUS_USB, BUS_ACPI, BUS_PLATFORM, BUS_VIRTUAL };
enum device_state { DEV_STATE_UNINIT=0, DEV_STATE_PROBED, DEV_STATE_STARTED,
                    DEV_STATE_SUSPENDED, DEV_STATE_FAILED, DEV_STATE_REMOVED };

enum device_flags {
    DEV_FLAG_VIRTUAL     = 1u << 0,
    DEV_FLAG_HOTPLUG     = 1u << 1,
    DEV_FLAG_DMA_CAPABLE = 1u << 2,
    DEV_FLAG_MSI         = 1u << 3,
    DEV_FLAG_MSIX        = 1u << 4,
};

struct driver_ops;

typedef struct device_struct {
    char     name[DRV_NAME_MAX];
    uint32_t handle;

    uint16_t vendor_id;
    uint16_t product_id;
    uint8_t  revision;
    uint8_t  class_code;
    uint8_t  subclass;
    uint8_t  prog_if;

    enum device_bus bus;
    uint8_t  bus_num;
    uint16_t segment;
    uint8_t  slot;
    uint8_t  func;

    uint32_t bars[DRV_MAX_BARS];
    uint64_t  bar_size[DRV_MAX_BARS];
    uint32_t  irq;
    uint32_t  flags;

    enum device_type  type;
    enum device_state state;
    enum driver_type driver;
    const struct driver_ops *ops;
    void *priv;

    struct device_struct *parent;
    int refcount;
    uint8_t absent_scans;  /* пропущенных сканов подряд в pdupdate (grace-период) */
    uint8_t probe_attempts; /* проваленных проб подряд (для лимита ретраев drvm) */
} device_t;

struct driver_ops {
    int  (*probe)(device_t *dev);
    int  (*start)(device_t *dev);
    void (*stop)(device_t *dev);
    void (*remove)(device_t *dev);
    int  (*ioctl)(device_t *dev, unsigned long cmd, void *arg);
};

extern device_t drvs[DRV_DEVICES_MAX_COUNT];

int  pci_scan_devices(device_t *out, int max);
void drvf_init(void);
void pdupdate(void);

/* PCI Inteface */
uint32_t pci_cfg_read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off);
uint16_t pci_cfg_read16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off);
uint8_t pci_cfg_read8(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off);
void pci_cfg_write32(uint8_t bus, uint8_t slot, uint8_t func,
                            uint8_t off, uint32_t val);
uint64_t pci_bar_size(uint8_t bus, uint8_t slot, uint8_t func,
                             int bar_idx, uint32_t raw);
uint64_t pci_bar_address(const device_t *dev, int bar_idx);
enum device_type pci_classify(uint8_t class_code, uint8_t subclass,
                                     uint8_t prog_if);

/* Обход реестра устройств для /sys: cb вызывается для каждой занятой записи. */
void drvf_foreach(void (*cb)(device_t *d, void *ctx), void *ctx);
/* Устройство по стабильному handle (не меняется между сканами). NULL, если нет. */
device_t *drvf_by_handle(uint32_t handle);

#endif