#ifndef DISKSERVICE_H
#define DISKSERVICE_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define DISK_NAME_MAX       32
#define DISK_MODEL_MAX      64
#define DISK_SERIAL_MAX     32
#define DISK_HASH_BUCKETS   32

typedef enum {
    DISK_TYPE_UNKNOWN = 0,
    DISK_TYPE_SATA,       /* sda, sdb...    */
    DISK_TYPE_NVME,       /* nvme0n1...     */
    DISK_TYPE_VIRTIO,     /* vda, vdb...    */
    DISK_TYPE_IDE,        /* hda, hdb...    */
    DISK_TYPE_RAMDISK,    /* ram0, ram1...  */
    DISK_TYPE_USB         /* USB-накопитель: те же sd-имена, что SATA (как в Linux) */
} disk_type_t;

typedef struct disk disk_t;

/* Интерфейс операций низкоуровневого драйвера (AHCI, NVMe, VirtIO) */
typedef struct {
    int (*read_blocks)(disk_t *disk, uint64_t lba, uint32_t count, void *buf);
    int (*write_blocks)(disk_t *disk, uint64_t lba, uint32_t count, const void *buf);
    int (*flush)(disk_t *disk);
} disk_ops_t;

/* Метаданные и дескриптор блочного устройства */
struct disk {
    uint32_t        id;                        /* Уникальный числовой ID */
    char            name[DISK_NAME_MAX];       /* Абстрактное системное имя (напр. "sda") */
    char            model[DISK_MODEL_MAX];     /* Название модели (напр. "Samsung SSD 860") */
    char            serial[DISK_SERIAL_MAX];   /* Серийный номер */
    
    disk_type_t     type;                      /* Тип шины / устройства */
    uint64_t        sectors;                   /* Общее количество секторов */
    uint32_t        sector_size;               /* Размер сектора (обычно 512 или 4096) */
    uint64_t        capacity_bytes;            /* Общий объём в байтах */
    bool            read_only;                 /* Флаг защиты от записи */

    const disk_ops_t *ops;                     /* Таблица операций драйвера */
    void             *priv;                    /* Приватные данные драйвера (напр. ahci_port_t*) */

    /* Внутренние поля для хэширования и связного списка */
    uint32_t        name_hash;
    disk_t         *hash_next;
    disk_t         *list_next;
};

/* ========================================================================= */
/* API службы дисков                                                         */
/* ========================================================================= */

void diskservice_init(void);

/* Регистрация нового диска в системе.
 * Если name == NULL, имя будет сгенерировано автоматически (sda, nvme0n1 и т.д.) */
disk_t *disk_register(disk_type_t type,
                      const char *custom_name,
                      const char *model,
                      uint64_t sectors,
                      uint32_t sector_size,
                      const disk_ops_t *ops,
                      void *priv);

/* Удаление диска (hot-unplug) */
int disk_unregister(disk_t *disk);

/* Быстрый поиск диска по имени (через хэш-таблицу O(1)) */
disk_t *disk_get_by_name(const char *name);

/* Поиск по уникальному ID */
disk_t *disk_get_by_id(uint32_t id);

/* Количество зарегистрированных дисков */
size_t disk_get_count(void);

/* Итератор по всем дискам */
void disk_foreach(void (*callback)(disk_t *d, void *ctx), void *ctx);

/* Уведомление о появлении/исчезновении диска (hotplug).
 * Вызывается синхронно из disk_register/disk_unregister (до free).
 * Используется VFS для позднего automount корня с USB-флешки
 * и для_detach монтирований при извлечении носителя. */
typedef void (*disk_notify_fn)(void *ctx, disk_t *disk, bool added);
void disk_set_notify_cb(disk_notify_fn cb, void *ctx);

/* ========================================================================= */
/* Операции чтения / записи (для VFS и файловых систем)                      */
/* ========================================================================= */

/* Чтение секторов (LBA) */
int disk_read_blocks(disk_t *d, uint64_t lba, uint32_t count, void *buf);

/* Запись секторов (LBA) */
int disk_write_blocks(disk_t *d, uint64_t lba, uint32_t count, const void *buf);

/* Байтовое чтение с произвольным смещением (автоматически рассчитывает LBA и маскирует границы) */
int disk_read_bytes(disk_t *d, uint64_t byte_offset, size_t bytes, void *buf);

/* Байтовая запись с произвольным смещением */
int disk_write_bytes(disk_t *d, uint64_t byte_offset, size_t bytes, const void *buf);

/* Сброс кэша устройства на физический накопитель */
int disk_flush(disk_t *d);

#endif /* DISKSERVICE_H */