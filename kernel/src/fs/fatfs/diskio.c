#include <ff.h>
#include <diskio.h>
#include <fs/vfs.h>
#include <services/diskservice.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#define FATDISK_SLOTS 8

struct fatdisk_slot {
    bool used;
    disk_t *disk;
    uint64_t base_bytes;
    uint64_t size_bytes;
    uint32_t sector_size;
};

static struct fatdisk_slot s_slots[FATDISK_SLOTS];

int fatdisk_attach(disk_t *disk, uint64_t base_bytes, uint64_t size_bytes)
{
    for (int i = 0; i < FATDISK_SLOTS; i++) {
        if (!s_slots[i].used) {
            s_slots[i].used = true;
            s_slots[i].disk = disk;
            s_slots[i].base_bytes = base_bytes;
            s_slots[i].size_bytes = size_bytes;
            s_slots[i].sector_size = disk->sector_size ? disk->sector_size : 512;
            return i;
        }
    }
    return -1;
}

void fatdisk_detach(int pdrv)
{
    if (pdrv < 0 || pdrv >= FATDISK_SLOTS)
        return;
    s_slots[pdrv].used = false;
    s_slots[pdrv].disk = NULL;
}

static struct fatdisk_slot *slot_of(BYTE pdrv)
{
    if (pdrv >= FATDISK_SLOTS || !s_slots[pdrv].used)
        return NULL;
    return &s_slots[pdrv];
}

static void civil_from_days(int64_t z, int *y, int *m, int *d)
{
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    uint64_t doe = (uint64_t)(z - era * 146097);
    uint64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t yy = (int64_t)yoe + era * 400;
    uint64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    uint64_t mp = (5 * doy + 2) / 153;
    uint64_t dd = doy - (153 * mp + 2) / 5 + 1;
    uint64_t mm = mp < 10 ? mp + 3 : mp - 9;
    yy += (mm <= 2);
    *y = (int)yy;
    *m = (int)mm;
    *d = (int)dd;
}

DWORD get_fattime(void)
{
    int64_t sec = vfs_now_sec();
    if (sec < 0)
        sec = 0;
    int64_t days = sec / 86400;
    int64_t rem = sec % 86400;
    int y, mo, d;
    civil_from_days(days, &y, &mo, &d);
    if (y < 1980) {
        y = 1980;
        mo = 1;
        d = 1;
    }
    if (y > 2107)
        y = 2107;
    int hh = (int)(rem / 3600);
    int mi = (int)((rem % 3600) / 60);
    int ss = (int)(rem % 60);
    DWORD date = ((DWORD)(y - 1980) << 25) | ((DWORD)mo << 21) | ((DWORD)d << 16);
    DWORD time = ((DWORD)hh << 11) | ((DWORD)mi << 5) | ((DWORD)(ss / 2));
    return date | time;
}

DSTATUS disk_initialize(BYTE pdrv)
{
    struct fatdisk_slot *s = slot_of(pdrv);
    if (!s)
        return STA_NOINIT | STA_NODISK;
    if (s->disk->read_only)
        return STA_PROTECT;
    return 0;
}

DSTATUS disk_status(BYTE pdrv)
{
    struct fatdisk_slot *s = slot_of(pdrv);
    if (!s)
        return STA_NOINIT | STA_NODISK;
    if (s->disk->read_only)
        return STA_PROTECT;
    return 0;
}

DRESULT disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count)
{
    struct fatdisk_slot *s = slot_of(pdrv);
    if (!s)
        return RES_NOTRDY;
    uint64_t off = s->base_bytes + (uint64_t)sector * s->sector_size;
    uint64_t len = (uint64_t)count * s->sector_size;
    if (off + len > s->base_bytes + s->size_bytes)
        return RES_PARERR;
    if (disk_read_bytes(s->disk, off, (size_t)len, buff) != 0)
        return RES_ERROR;
    return RES_OK;
}

DRESULT disk_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count)
{
    struct fatdisk_slot *s = slot_of(pdrv);
    if (!s)
        return RES_NOTRDY;
    if (s->disk->read_only)
        return RES_WRPRT;
    uint64_t off = s->base_bytes + (uint64_t)sector * s->sector_size;
    uint64_t len = (uint64_t)count * s->sector_size;
    if (off + len > s->base_bytes + s->size_bytes)
        return RES_PARERR;
    if (disk_write_bytes(s->disk, off, (size_t)len, buff) != 0)
        return RES_ERROR;
    return RES_OK;
}

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff)
{
    struct fatdisk_slot *s = slot_of(pdrv);
    if (!s)
        return RES_NOTRDY;
    switch (cmd) {
    case CTRL_SYNC:
        return disk_flush(s->disk) == 0 ? RES_OK : RES_ERROR;
    case GET_SECTOR_COUNT:
        *(LBA_t *)buff = (LBA_t)(s->size_bytes / s->sector_size);
        return RES_OK;
    case GET_SECTOR_SIZE:
        *(WORD *)buff = (WORD)s->sector_size;
        return RES_OK;
    case GET_BLOCK_SIZE:
        *(DWORD *)buff = 1;
        return RES_OK;
    case CTRL_TRIM:
        return RES_OK;
    default:
        return RES_PARERR;
    }
}
