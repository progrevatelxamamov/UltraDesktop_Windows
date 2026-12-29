#ifndef __PCI_H
#define __PCI_H

/*
 * Минимум PCI-поверхности libpayload для нашего OSL.
 * Реального PCI-сканирования нет (LP_USB_PCI=0): контроллеры находит
 * drvm, а pci_read_config* нужны только quirks.c - заглушки в ud_osl.c
 * возвращают 0 (quirks не применяются).
 */
#include <stdint.h>

typedef uint32_t pcidev_t;

#define PCI_DEV(bus, dev, func) \
	(((uint32_t)(bus) << 16) | ((uint32_t)(dev) << 11) | ((uint32_t)(func) << 8))

#define REG_VENDOR_ID        0x00
#define REG_DEVICE_ID        0x02
#define REG_COMMAND          0x04
#define REG_HEADER_TYPE      0x0E
#define REG_SECONDARY_BUS    0x19

#define HEADER_TYPE_MULTIFUNCTION 0x80
#define HEADER_TYPE_BRIDGE        0x01

#define PCI_COMMAND          0x04
#define PCI_COMMAND_MASTER   0x0004

#define PCI_BASE_ADDRESS_0   0x10
#define PCI_BASE_ADDRESS_1   0x14
#define PCI_BASE_ADDRESS_MEM_MASK 0xFFFFFFF0u

uint8_t  pci_read_config8(pcidev_t dev, uint8_t where);
uint16_t pci_read_config16(pcidev_t dev, uint8_t where);
uint32_t pci_read_config32(pcidev_t dev, uint8_t where);
void pci_write_config8(pcidev_t dev, uint8_t where, uint8_t val);
void pci_write_config16(pcidev_t dev, uint8_t where, uint16_t val);
void pci_write_config32(pcidev_t dev, uint8_t where, uint32_t val);

#endif
