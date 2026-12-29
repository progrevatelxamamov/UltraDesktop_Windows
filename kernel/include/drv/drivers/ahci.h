#ifndef DRV_AHCI_H
#define DRV_AHCI_H

// Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git

#include <stdint.h>
#include <stdbool.h>
#include <drv/drvf.h>
#include <drv/drvm.h>
#include <services/diskservice.h>

#define AHCI_MAX_DISKS 8

typedef struct {
    volatile uint8_t *abar;
    int      port_num;
    uint64_t clb_phys;
    uint64_t fb_phys;
    uint64_t ct_phys;
    uint64_t buf_phys;
    uint8_t *buf;
    uint64_t sectors;
    char     model[41];
    bool     present;
    disk_t  *disk;      /* запись в diskservice (для unregister при remove) */
} ahci_disk_t;

extern driver_t g_ahci_driver;

int  ahci_get_disk_count(void);
bool ahci_read_sector(uint32_t lba, void *buf);
bool ahci_write_sector(uint32_t lba, const void *buf);
bool ahci_disk_read(int disk, uint64_t lba, void *buf, uint32_t count);
bool ahci_disk_write(int disk, uint64_t lba, const void *buf, uint32_t count);
const char *ahci_disk_model(int disk);
uint64_t    ahci_disk_sectors(int disk);

#endif