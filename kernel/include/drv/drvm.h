#ifndef DRVM_H
#define DRVM_H

#include <drv/drvf.h>

typedef struct driver {
    char     name[DRV_NAME_MAX];

    uint16_t vendor_id;
    uint16_t product_id;

    uint8_t  class_code;
    uint8_t  subclass;
    uint8_t  prog_if;

    enum device_bus  bus;
    enum device_type type;

    const struct driver_ops *ops;
    void *priv;
} driver_t;

void register_driver(driver_t *drv);
void unregister_driver(const char name[DRV_NAME_MAX]);

void match_driver(device_t *dev);

void drvm_init(void);
void drvm_global_devices_update(void);

/* Обход зарегистрированных драйверов (для /sys/bus/pci/drivers). */
void drvm_foreach(void (*cb)(driver_t *drv, void *ctx), void *ctx);

#endif