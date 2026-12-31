#include <services/diskservice.h>
#include <services/partservice.h>
#include <mm/malloc.h>
#include <memory.h>
#include <klog.h>
#include <stb.h>

static disk_t *g_hash_table[DISK_HASH_BUCKETS];
static disk_t *g_disk_list_head = NULL;
static size_t  g_disk_count     = 0;
static uint32_t g_next_disk_id  = 1;

static disk_notify_fn g_notify_cb  = NULL;
static void          *g_notify_ctx = NULL;

void disk_set_notify_cb(disk_notify_fn cb, void *ctx)
{
    g_notify_cb  = cb;
    g_notify_ctx = ctx;
}

/* Счетчики для автогенерации абстрактных имен */
static uint32_t g_sata_idx   = 0;
static uint32_t g_nvme_idx   = 0;
static uint32_t g_virtio_idx = 0;
static uint32_t g_ram_idx    = 0;

/* ========================================================================= */
/* Хэш-функция FNV-1a (32-bit) для строк                                     */
/* ========================================================================= */
static uint32_t hash_string(const char *str) {
    uint32_t hash = 2166136261u;
    while (*str) {
        hash ^= (uint8_t)*str++;
        hash *= 16777619u;
    }
    return hash;
}

static inline size_t hash_bucket(uint32_t hash) {
    return hash % DISK_HASH_BUCKETS;
}

/* ========================================================================= */
/* Инициализация службы                                                      */
/* ========================================================================= */
void diskservice_init(void) {
    memset(g_hash_table, 0, sizeof(g_hash_table));
    g_disk_list_head = NULL;
    g_disk_count     = 0;
    g_next_disk_id   = 1;
    g_sata_idx       = 0;
    g_nvme_idx       = 0;
    g_virtio_idx     = 0;
    g_ram_idx        = 0;
    klog_loginfo("DiskService initialized!\n\r");
}

/* ========================================================================= */
/* Генерация системного имени в стиле Linux (sda, nvme0n1...)                */
/* ========================================================================= */
static void generate_disk_name(disk_type_t type, char *out, size_t max) {
    switch (type) {
    case DISK_TYPE_SATA:
    case DISK_TYPE_IDE:
    case DISK_TYPE_USB:
        if (g_sata_idx < 26) {
            stbsp_snprintf(out, max, "sd%c", 'a' + (char)g_sata_idx);
        } else {
            /* После sdz идем в sdaa, sdab... */
            stbsp_snprintf(out, max, "sd%c%c", 
                           'a' + (char)(g_sata_idx / 26 - 1), 
                           'a' + (char)(g_sata_idx % 26));
        }
        g_sata_idx++;
        break;

    case DISK_TYPE_NVME:
        stbsp_snprintf(out, max, "nvme%un1", g_nvme_idx++);
        break;

    case DISK_TYPE_VIRTIO:
        stbsp_snprintf(out, max, "vd%c", 'a' + (char)(g_virtio_idx++ % 26));
        break;

    case DISK_TYPE_RAMDISK:
        stbsp_snprintf(out, max, "ram%u", g_ram_idx++);
        break;

    default:
        stbsp_snprintf(out, max, "disk%u", g_next_disk_id);
        break;
    }
}

/* ========================================================================= */
/* Регистрация диска                                                         */
/* ========================================================================= */
disk_t *disk_register(disk_type_t type,
                      const char *custom_name,
                      const char *model,
                      uint64_t sectors,
                      uint32_t sector_size,
                      const disk_ops_t *ops,
                      void *priv)
{
    if (!ops || sectors == 0) return NULL;
    if (sector_size == 0) sector_size = 512;

    disk_t *d = (disk_t *)malloc(sizeof(disk_t));
    if (!d) return NULL;
    memset(d, 0, sizeof(*d));

    d->id = g_next_disk_id++;
    d->type = type;
    d->sectors = sectors;
    d->sector_size = sector_size;
    d->capacity_bytes = sectors * (uint64_t)sector_size;
    d->ops = ops;
    d->priv = priv;
    d->read_only = false;

    if (custom_name && custom_name[0] != '\0') {
        stbsp_snprintf(d->name, sizeof(d->name), "%s", custom_name);
    } else {
        generate_disk_name(type, d->name, sizeof(d->name));
    }

    if (model && model[0] != '\0') {
        stbsp_snprintf(d->model, sizeof(d->model), "%s", model);
    } else {
        stbsp_snprintf(d->model, sizeof(d->model), "Generic Block Device");
    }

    /* Добавляем в хэш-таблицу по имени */
    d->name_hash = hash_string(d->name);
    size_t bucket = hash_bucket(d->name_hash);
    d->hash_next = g_hash_table[bucket];
    g_hash_table[bucket] = d;

    /* Добавляем в общий список */
    d->list_next = g_disk_list_head;
    g_disk_list_head = d;
    g_disk_count++;

    uint64_t cap_mb = d->capacity_bytes / (1024 * 1024);
    uint64_t cap_gb = cap_mb / 1024;

    if (cap_gb > 0) {
        kprintf(0, "[DISK] Registered /dev/%s: %s (%llu GB, %llu sectors)\n\r",
                d->name, d->model, cap_gb, d->sectors);
    } else {
        kprintf(0, "[DISK] Registered /dev/%s: %s (%llu MB, %llu sectors)\n\r",
                d->name, d->model, cap_mb, d->sectors);
    }

    part_cache_invalidate(d->name);
    if (g_notify_cb)
        g_notify_cb(g_notify_ctx, d, true);

    return d;
}

/* ========================================================================= */
/* Удаление диска                                                            */
/* ========================================================================= */
int disk_unregister(disk_t *disk) {
    if (!disk) return -1;

    /* Удаляем из хэш-таблицы */
    size_t bucket = hash_bucket(disk->name_hash);
    disk_t **curr_h = &g_hash_table[bucket];
    while (*curr_h) {
        if (*curr_h == disk) {
            *curr_h = disk->hash_next;
            break;
        }
        curr_h = &(*curr_h)->hash_next;
    }

    /* Удаляем из общего связного списка */
    disk_t **curr_l = &g_disk_list_head;
    while (*curr_l) {
        if (*curr_l == disk) {
            *curr_l = disk->list_next;
            break;
        }
        curr_l = &(*curr_l)->list_next;
    }

    kprintf(0, "[DISK] Unregistered /dev/%s\n\r", disk->name);
    g_disk_count--;
    /* Уведомление до free: обработчик (VFS) ещё может читать имя диска.
       Для корневого диска обработчик уходит в BSOD и не возвращает. */
    part_cache_invalidate(disk->name);
    if (g_notify_cb)
        g_notify_cb(g_notify_ctx, disk, false);
    free(disk);
    return 0;
}

/* ========================================================================= */
/* Поиск по имени через Хэш-таблицу O(1)                                     */
/* ========================================================================= */
disk_t *disk_get_by_name(const char *name) {
    if (!name || name[0] == '\0') return NULL;

    uint32_t hash = hash_string(name);
    size_t bucket = hash_bucket(hash);

    disk_t *curr = g_hash_table[bucket];
    while (curr) {
        if (curr->name_hash == hash) {
            if (strcmp(curr->name, name) == 0) {
                return curr;
            }
        }
        curr = curr->hash_next;
    }
    return NULL;
}

disk_t *disk_get_by_id(uint32_t id) {
    disk_t *curr = g_disk_list_head;
    while (curr) {
        if (curr->id == id) return curr;
        curr = curr->list_next;
    }
    return NULL;
}

size_t disk_get_count(void) {
    return g_disk_count;
}

void disk_foreach(void (*callback)(disk_t *d, void *ctx), void *ctx) {
    if (!callback) return;
    disk_t *curr = g_disk_list_head;
    while (curr) {
        callback(curr, ctx);
        curr = curr->list_next;
    }
}

/* ========================================================================= */
/* I/O: Посекторные операции                                                 */
/* ========================================================================= */
int disk_read_blocks(disk_t *d, uint64_t lba, uint32_t count, void *buf) {
    if (!d || !buf || !d->ops || !d->ops->read_blocks) return -1;
    if (lba + count > d->sectors) return -2; /* Выход за границы LBA */

    return d->ops->read_blocks(d, lba, count, buf);
}

int disk_write_blocks(disk_t *d, uint64_t lba, uint32_t count, const void *buf) {
    if (!d || !buf || !d->ops || !d->ops->write_blocks) return -1;
    if (d->read_only) return -3;
    if (lba + count > d->sectors) return -2;

    return d->ops->write_blocks(d, lba, count, buf);
}

int disk_flush(disk_t *d) {
    if (!d) return -1;
    if (d->ops && d->ops->flush)
        return d->ops->flush(d);
    return 0;
}

/* ========================================================================= */
/* I/O: Произвольное байтовое чтение (с выравниванием по границам секторов) */
/* ========================================================================= */
int disk_read_bytes(disk_t *d, uint64_t byte_offset, size_t bytes, void *buf) {
    if (!d || !buf || bytes == 0) return -1;
    if (byte_offset + bytes > d->capacity_bytes) return -2;

    uint32_t ss = d->sector_size;
    uint64_t start_lba = byte_offset / ss;
    uint32_t offset_in_first = byte_offset % ss;

    uint8_t *dst = (uint8_t *)buf;
    size_t remaining = bytes;

    /* Временный буфер под один сектор для невыровненных краев */
    uint8_t *sector_tmp = (uint8_t *)malloc(ss);
    if (!sector_tmp) return -4;

    /* 1. Чтение невыровненной головной части */
    if (offset_in_first != 0) {
        if (disk_read_blocks(d, start_lba, 1, sector_tmp) != 0) {
            free(sector_tmp);
            return -5;
        }

        size_t chunk = ss - offset_in_first;
        if (chunk > remaining) chunk = remaining;

        memcpy(dst, sector_tmp + offset_in_first, chunk);
        dst += chunk;
        remaining -= chunk;
        start_lba++;
    }

    /* 2. Чтение полных выровненных секторов напрямую в целевой буфер */
    uint32_t full_blocks = (uint32_t)(remaining / ss);
    if (full_blocks > 0) {
        if (disk_read_blocks(d, start_lba, full_blocks, dst) != 0) {
            free(sector_tmp);
            return -5;
        }
        size_t full_bytes = (size_t)full_blocks * ss;
        dst += full_bytes;
        remaining -= full_bytes;
        start_lba += full_blocks;
    }

    /* 3. Чтение невыровненной хвостовой части */
    if (remaining > 0) {
        if (disk_read_blocks(d, start_lba, 1, sector_tmp) != 0) {
            free(sector_tmp);
            return -5;
        }
        memcpy(dst, sector_tmp, remaining);
    }

    free(sector_tmp);
    return 0;
}

/* ========================================================================= */
/* I/O: Произвольная байтовая запись (Read-Modify-Write для краев)           */
/* ========================================================================= */
int disk_write_bytes(disk_t *d, uint64_t byte_offset, size_t bytes, const void *buf) {
    if (!d || !buf || bytes == 0) return -1;
    if (d->read_only) return -3;
    if (byte_offset + bytes > d->capacity_bytes) return -2;

    uint32_t ss = d->sector_size;
    uint64_t start_lba = byte_offset / ss;
    uint32_t offset_in_first = byte_offset % ss;

    const uint8_t *src = (const uint8_t *)buf;
    size_t remaining = bytes;

    uint8_t *sector_tmp = (uint8_t *)malloc(ss);
    if (!sector_tmp) return -4;

    /* 1. Запись невыровненного начала через Read-Modify-Write */
    if (offset_in_first != 0) {
        if (disk_read_blocks(d, start_lba, 1, sector_tmp) != 0) {
            free(sector_tmp);
            return -5;
        }

        size_t chunk = ss - offset_in_first;
        if (chunk > remaining) chunk = remaining;

        memcpy(sector_tmp + offset_in_first, src, chunk);
        if (disk_write_blocks(d, start_lba, 1, sector_tmp) != 0) {
            free(sector_tmp);
            return -5;
        }

        src += chunk;
        remaining -= chunk;
        start_lba++;
    }

    /* 2. Запись полных блоков */
    uint32_t full_blocks = (uint32_t)(remaining / ss);
    if (full_blocks > 0) {
        if (disk_write_blocks(d, start_lba, full_blocks, src) != 0) {
            free(sector_tmp);
            return -5;
        }
        size_t full_bytes = (size_t)full_blocks * ss;
        src += full_bytes;
        remaining -= full_bytes;
        start_lba += full_blocks;
    }

    /* 3. Запись невыровненного хвоста через Read-Modify-Write */
    if (remaining > 0) {
        if (disk_read_blocks(d, start_lba, 1, sector_tmp) != 0) {
            free(sector_tmp);
            return -5;
        }
        memcpy(sector_tmp, src, remaining);
        if (disk_write_blocks(d, start_lba, 1, sector_tmp) != 0) {
            free(sector_tmp);
            return -5;
        }
    }

    free(sector_tmp);
    return 0;
}