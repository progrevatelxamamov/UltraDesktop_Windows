#ifndef DRV_NVME_H
#define DRV_NVME_H

// Портировано из ЫвакОС: https://github.com/philipbox-dev/YvakOS.git

#include <stdint.h>
#include <stdbool.h>
#include <drv/drvf.h>
#include <drv/drvm.h>
#include <services/diskservice.h>

#define NVME_MAX_CTRL   4
#define NVME_MAX_DISKS  16

/* Экспорт драйвера для drvm.c */
extern driver_t g_nvme_driver;

/* API */
int         nvme_get_disk_count(void);
uint64_t    nvme_disk_sectors(int i);
const char *nvme_disk_model(int i);
bool        nvme_disk_read(int i, uint64_t lba, void *buf, uint32_t count);
bool        nvme_disk_write(int i, uint64_t lba, const void *buf, uint32_t count);
void        nvme_shutdown(void);

#endif /* DRV_NVME_H */