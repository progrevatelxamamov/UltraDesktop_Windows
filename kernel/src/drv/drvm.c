#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <drv/drvf.h>
#include <drv/drvm.h>
#include <klog.h>
#include <scheduler/scheduler.h>
#include <string.h>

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

/* Кого пробовать: НЕ по dev->driver. Успешный старт писал туда driver->type,
   а у intel-i915-lite/nvidia type == 0 == NO_DRIVER == DEV_TYPE_UNKNOWN:
   предикат "driver == NO_DRIVER" оставался истинным и после удачного старта,
   rescan каждые 2 с перепроверял устройство (у Intel каждый раз полный
   поиск HDMI - полминуты "зависания" и спам в лог), а guard на 16-й пробе
   хоронил рабочий драйвер tombstone-ом. Правда о пробах - в state. */
static bool dev_needs_probe(const device_t *dev) {
    if (dev->state == DEV_STATE_STARTED || dev->state == DEV_STATE_PROBED)
        return false;
    return !dev_tombstoned(dev);
}

/* Попытки проб по идентичности устройства (vendor+product+BDF).
   Нужен, потому что pdupdate при флаппинге скана пересоздаёт device_t
   с memset-ом: probe_attempts в записи обнуляется, и tombstone по
   записи не срабатывает - на двухкарточном ноуте это давало бесконечный
   "Driver probe and start: intel-i915" каждые 2 секунды из rescan-потока. */
#define PROBE_GUARD_COUNT 32
#define PROBE_GUARD_MAX_FAILURES 3
#define PROBE_GUARD_MAX_PROBES 16

typedef struct {
    uint16_t vendor, product;
    uint8_t bus, slot, func;
    uint8_t probes, failures;
    bool used, logged;
} probe_guard_t;

static probe_guard_t probe_guards[PROBE_GUARD_COUNT];

static probe_guard_t *probe_guard_for(const device_t *dev, bool create) {
    if (dev->bus != BUS_PCI)
        return NULL;
    probe_guard_t *free_slot = NULL;
    for (int i = 0; i < PROBE_GUARD_COUNT; i++) {
        probe_guard_t *g = &probe_guards[i];
        if (!g->used) {
            if (!free_slot)
                free_slot = g;
            continue;
        }
        if (g->vendor == dev->vendor_id && g->product == dev->product_id &&
            g->bus == dev->bus_num && g->slot == dev->slot && g->func == dev->func)
            return g;
    }
    if (!create || !free_slot)
        return NULL;
    memset(free_slot, 0, sizeof(*free_slot));
    free_slot->vendor = dev->vendor_id;
    free_slot->product = dev->product_id;
    free_slot->bus = dev->bus_num;
    free_slot->slot = dev->slot;
    free_slot->func = dev->func;
    free_slot->used = true;
    return free_slot;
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
        if (dev_needs_probe(&drvs[i])) {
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

    if (dev->state == DEV_STATE_STARTED || dev->state == DEV_STATE_PROBED) return;

    /* Проба падала уже DRV_PROBE_MAX_ATTEMPTS раз: не повторяем каждые 2 с
       из rescan-потока - это давало бесконечный "Driver probe and start" и
       дубли регистраций от побочных эффектов проб. Передёргивание создаёт
       свежий UNINIT-девайс в pdupdate (счётчик сброшен memset-ом). */
    if (dev_tombstoned(dev)) return;
    {
        probe_guard_t *g = probe_guard_for(dev, false);
        if (g && (g->failures >= PROBE_GUARD_MAX_FAILURES ||
                  g->probes >= PROBE_GUARD_MAX_PROBES)) {
            if (!g->logged) {
                g->logged = true;
                klog_loginfo("Driver probe tombstoned (guard, probes %u failures %u): %s\n\r",
                             g->probes, g->failures, dev->name);
            }
            dev->state = DEV_STATE_FAILED;
            return;
        }
    }
    probe_guard_t *guard = probe_guard_for(dev, true);

    for (uint64_t i = 0; i < DRIVERS_MAX_COUNT; i++) {
        driver_t *driverc = drivers[i];
        if (!driverc) continue;

        if (!driver_matches_device(driverc, dev)) continue;

        dev->driver = driverc->type;
        dev->ops    = driverc->ops;
        dev->priv   = driverc->priv;

        bool failed = false;

        if (guard) guard->probes++;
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
                    if (guard) {
                        guard->failures = 0;
                        guard->probes = 0; /* успех не копит попыток к tombstone */
                    }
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
            if (guard) {
                guard->failures++;
                dev->probe_attempts = guard->failures;
            }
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
        if (dev_needs_probe(&drvs[i])) {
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
void drvm_foreach(void (*cb)(driver_t *drv, void *ctx), void *ctx)
{
    for (uint64_t i = 0; i < DRIVERS_MAX_COUNT; i++) {
        if (drivers[i])
            cb(drivers[i], ctx);
    }
}
