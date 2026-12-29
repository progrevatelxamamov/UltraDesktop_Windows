#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <drv/drvf.h>
#include <drv/drvm.h>
#include <klog.h>
#include <scheduler/scheduler.h>

#define DRIVERS_MAX_COUNT (DRV_DEVICES_MAX_COUNT * 2)

static driver_t *drivers[DRIVERS_MAX_COUNT];

extern device_t drvs[DRV_DEVICES_MAX_COUNT];
extern bool drvs_des[DRV_DEVICES_MAX_COUNT];

static bool str_equal(const char *a, const char *b, size_t max) {
    if (!a || !b) return false;
    for (size_t i = 0; i < max; i++) {
        if (a[i] != b[i]) return false;
        if (a[i] == '\0') return true;
    }
    return true;
}

static bool driver_matches_device(const driver_t *driver, const device_t *dev) {
    if (!driver || !dev) return false;

    bool has_criteria = false;

    if (driver->bus != 0) {
        if (driver->bus != dev->bus) return false;
        has_criteria = true;
    }

    if (driver->vendor_id != 0) {
        if (driver->vendor_id != dev->vendor_id) return false;
        has_criteria = true;
    }

    if (driver->product_id != 0) {
        if (driver->product_id != dev->product_id) return false;
        has_criteria = true;
    }

    if (driver->class_code != 0) {
        if (driver->class_code != dev->class_code) return false;
        has_criteria = true;
    }

    if (driver->subclass != 0) {
        if (driver->subclass != dev->subclass) return false;
        has_criteria = true;
    }

    if (driver->prog_if != 0) {
        if (driver->prog_if != dev->prog_if) return false;
        has_criteria = true;
    }

    if (driver->type != 0) {
        if (driver->type != dev->type) return false;
        has_criteria = true;
    }

    return has_criteria;
}

bool first_init = true;

#define DRV_PROBE_MAX_ATTEMPTS 3

static bool dev_tombstoned(const device_t *dev) {
    return dev->state == DEV_STATE_FAILED &&
           dev->probe_attempts >= DRV_PROBE_MAX_ATTEMPTS;
}

void register_driver(driver_t *drv) {
    if (!drv) return;

    for (uint64_t i = 0; i < DRIVERS_MAX_COUNT; i++) {
        if (drivers[i] == drv) return;
    }

    int64_t free_slot = -1;
    for (uint64_t i = 0; i < DRIVERS_MAX_COUNT; i++) {
        if (drivers[i] == NULL) {
            free_slot = (int64_t)i;
            break;
        }
    }

    if (free_slot < 0) return;

    drv->name[DRV_NAME_MAX - 1] = '\0';
    drivers[free_slot] = drv;

    if (first_init) return;

    for (uint64_t i = 0; i < DRV_DEVICES_MAX_COUNT; i++) {
        if (!drvs_des[i]) continue;
        if ((drvs[i].driver == NO_DRIVER || drvs[i].state == DEV_STATE_UNINIT) &&
            !dev_tombstoned(&drvs[i])) {
            match_driver(&drvs[i]);
        }
    }
}

void unregister_driver(const char name[DRV_NAME_MAX]) {
    if (!name || name[0] == '\0') return;

    for (uint64_t i = 0; i < DRIVERS_MAX_COUNT; i++) {
        driver_t *drv = drivers[i];
        if (!drv) continue;

        if (str_equal(drv->name, name, DRV_NAME_MAX)) {
            for (uint64_t d = 0; d < DRV_DEVICES_MAX_COUNT; d++) {
                if (!drvs_des[d]) continue;

                device_t *dev = &drvs[d];
                if (dev->ops == drv->ops) {
                    if (dev->state == DEV_STATE_STARTED && dev->ops && dev->ops->stop) {
                        dev->ops->stop(dev);
                    }
                    if (dev->ops && dev->ops->remove) {
                        dev->ops->remove(dev);
                    }

                    dev->ops    = NULL;
                    dev->priv   = NULL;
                    dev->driver = NO_DRIVER;
                    dev->state  = DEV_STATE_UNINIT;
                }
            }

            drivers[i] = NULL;
            break;
        }
    }
}

void match_driver(device_t *dev) {
    if (!dev) return;

    if (dev->driver != NO_DRIVER && dev->state == DEV_STATE_STARTED) return;

    /* Проба падала уже DRV_PROBE_MAX_ATTEMPTS раз: не повторяем каждые 2 с
       из rescan-потока - это давало бесконечный "Driver probe and start" и
       дубли регистраций от побочных эффектов проб. Передёргивание создаёт
       свежий UNINIT-девайс в pdupdate (счётчик сброшен memset-ом). */
    if (dev_tombstoned(dev)) return;

    for (uint64_t i = 0; i < DRIVERS_MAX_COUNT; i++) {
        driver_t *driverc = drivers[i];
        if (!driverc) continue;

        if (!driver_matches_device(driverc, dev)) continue;

        dev->driver = driverc->type;
        dev->ops    = driverc->ops;
        dev->priv   = driverc->priv;

        bool failed = false;

        klog_loginfo("Driver probe and start: %s\n\r", driverc->name);
        if (dev->ops) {
            if (dev->ops->probe && dev->ops->probe(dev) != 0) {
                failed = true;
            } else {
                dev->state = DEV_STATE_PROBED;
                if (dev->ops->start && dev->ops->start(dev) != 0) {
                    failed = true;
                    if (dev->ops->remove) dev->ops->remove(dev);
                } else {
                    dev->state = DEV_STATE_STARTED;
                    dev->probe_attempts = 0;
                }
            }
        } else {
            failed = true;
        }
        if (failed) {
            klog_loginfo("Driver %s probe/start failed (attempt %u/%d): %s\n\r",
                         driverc->name, dev->probe_attempts + 1,
                         DRV_PROBE_MAX_ATTEMPTS, dev->name);
            if (dev->probe_attempts + 1 >= DRV_PROBE_MAX_ATTEMPTS)
                klog_loginfo("Driver probe tombstoned (no more retries): %s\n\r",
                             dev->name);
            dev->probe_attempts++;
            dev->state  = DEV_STATE_FAILED;
            dev->ops    = NULL;
            dev->priv   = NULL;
            dev->driver = NO_DRIVER;
            continue;
        }

        break;
    }
}

/* Периодический rescan PCI: новые устройства пробятся, исчезнувшие
 * получают stop/remove (pdupdate в drvf.c). Так работает PCI hotplug. */
static void pci_rescan_thread(void *arg) {
    (void)arg;
    for (;;) {
        sched_sleep_ms(2000);
        drvm_global_devices_update();
    }
}

void drvm_init(void) {
    for (uint64_t i = 0; i < DRV_DEVICES_MAX_COUNT; i++) {
        if (!drvs_des[i]) continue;
        if (drvs[i].driver == NO_DRIVER && !dev_tombstoned(&drvs[i])) {
            match_driver(&drvs[i]);
        }
    }
    if (first_init) {
        first_init = false;
        sched_spawn(pci_rescan_thread, NULL, 0);
    }
}

void drvm_global_devices_update(void) {
    pdupdate();
    drvm_init();
}