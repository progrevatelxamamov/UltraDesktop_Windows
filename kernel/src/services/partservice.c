#include <services/partservice.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <scheduler/scheduler.h>

#define PART_MAX_SECTOR_SIZE 65536u
#define PART_GPT_MAX_ENTRIES 4096u
#define PART_MAX_EBR_CHAIN 256
#define PART_GPT_HEADER_SIZE 92u

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p)
{
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static void wr64(uint8_t *p, uint64_t v)
{
    wr32(p, (uint32_t)(v & 0xFFFFFFFFu));
    wr32(p + 4, (uint32_t)((v >> 32) & 0xFFFFFFFFu));
}

static uint32_t sector_size_of(disk_t *disk)
{
    return disk->sector_size ? disk->sector_size : 512;
}

static uint64_t total_sectors_of(disk_t *disk, uint32_t ss)
{
    if (disk->sectors)
        return disk->sectors;
    if (disk->capacity_bytes)
        return disk->capacity_bytes / ss;
    return 0;
}

static uint32_t crc32_update(uint32_t state, const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        state ^= data[i];
        for (int k = 0; k < 8; k++) {
            uint32_t mask = (uint32_t)(-(int32_t)(state & 1u));
            state = (state >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return state;
}

static uint32_t crc32_compute(const uint8_t *data, size_t len)
{
    uint32_t state = crc32_update(0xFFFFFFFFu, data, len);
    return state ^ 0xFFFFFFFFu;
}

static int read_bytes_at(disk_t *disk, uint64_t off, void *buf, size_t len)
{
    if (disk_read_bytes(disk, off, len, buf) != 0)
        return -EIO;
    return 0;
}

static int write_bytes_at(disk_t *disk, uint64_t off, const void *buf,
                          size_t len)
{
    if (disk->read_only)
        return -EROFS;
    if (disk_write_bytes(disk, off, len, buf) != 0)
        return -EIO;
    return 0;
}

static int read_sector(disk_t *disk, uint32_t ss, uint64_t lba, void *buf)
{
    return read_bytes_at(disk, lba * ss, buf, ss);
}

static int write_sector(disk_t *disk, uint32_t ss, uint64_t lba,
                        const void *buf)
{
    return write_bytes_at(disk, lba * ss, buf, ss);
}

static bool is_extended_type(uint8_t type)
{
    return type == 0x05 || type == 0x0F || type == 0x85;
}

static void gen_guid(disk_t *disk, uint64_t salt, uint8_t out[PART_GUID_SIZE])
{
    static uint64_t counter;
    uint64_t x = sched_get_time_ns() ^ ((uint64_t)disk->id << 32) ^ salt ^
                 (counter++ * 0x9E3779B97F4A7C15ULL);
    for (int round = 0; round < 2; round++) {
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        uint64_t v = x * 0x2545F4914F6CDD1DULL;
        for (int i = 0; i < 8; i++)
            out[round * 8 + i] = (uint8_t)((v >> (i * 8)) & 0xFF);
    }
    out[7] = (uint8_t)((out[7] & 0x0F) | 0x40);
    out[8] = (uint8_t)((out[8] & 0x3F) | 0x80);
}

bool part_guid_is_zero(const uint8_t guid[PART_GUID_SIZE])
{
    for (int i = 0; i < PART_GUID_SIZE; i++) {
        if (guid[i])
            return false;
    }
    return true;
}

bool part_guid_equal(const uint8_t a[PART_GUID_SIZE],
                     const uint8_t b[PART_GUID_SIZE])
{
    return !memcmp(a, b, PART_GUID_SIZE);
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static bool parse_hex_field(const char *s, int digits, uint32_t *out)
{
    uint32_t v = 0;
    for (int i = 0; i < digits; i++) {
        int h = hex_val(s[i]);
        if (h < 0)
            return false;
        v = (v << 4) | (uint32_t)h;
    }
    *out = v;
    return true;
}

int part_guid_parse(const char *text, uint8_t out[PART_GUID_SIZE])
{
    if (!text || !out)
        return -EINVAL;
    if (strlen(text) != 36)
        return -EINVAL;
    if (text[8] != '-' || text[13] != '-' || text[18] != '-' || text[23] != '-')
        return -EINVAL;
    uint32_t f1, f2, f3;
    if (!parse_hex_field(text, 8, &f1))
        return -EINVAL;
    if (!parse_hex_field(text + 9, 4, &f2))
        return -EINVAL;
    if (!parse_hex_field(text + 14, 4, &f3))
        return -EINVAL;
    wr32(out, f1);
    wr16(out + 4, (uint16_t)f2);
    wr16(out + 6, (uint16_t)f3);
    const char *p = text + 19;
    for (int i = 0; i < 2; i++) {
        int hi = hex_val(p[i * 2]);
        int lo = hex_val(p[i * 2 + 1]);
        if (hi < 0 || lo < 0)
            return -EINVAL;
        out[8 + i] = (uint8_t)((hi << 4) | lo);
    }
    p = text + 24;
    for (int i = 0; i < 6; i++) {
        int hi = hex_val(p[i * 2]);
        int lo = hex_val(p[i * 2 + 1]);
        if (hi < 0 || lo < 0)
            return -EINVAL;
        out[10 + i] = (uint8_t)((hi << 4) | lo);
    }
    return 0;
}

int part_guid_format(const uint8_t guid[PART_GUID_SIZE], char *buf,
                     size_t size)
{
    if (!guid || !buf || size == 0)
        return -EINVAL;
    return snprintf(buf, size, "%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X",
                    rd32(guid), rd16(guid + 4), rd16(guid + 6), guid[8],
                    guid[9], guid[10], guid[11], guid[12], guid[13], guid[14],
                    guid[15]);
}

static const char *const s_gpt_well_known[PART_GPT_TYPE_COUNT] = {
    "C12A7328-F81F-11D2-BA4B-00A0C93EC93B",
    "21686148-6449-6E6F-744E-656564454649",
    "0FC63DAF-8483-4772-8E79-3D69D8477DE4",
    "0657FD6D-A4AB-43C4-84E5-0933C84B4F4F",
    "E6D6D379-F507-44C2-A23C-238F2A3DF928",
    "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7",
    "E3C9E316-0B5C-4DB8-817D-F92DF00215AE",
    "48465300-0000-11AA-AA11-00306543ECAC",
};

int part_gpt_well_known_guid(int type, uint8_t out[PART_GUID_SIZE])
{
    if (type < 0 || type >= PART_GPT_TYPE_COUNT || !out)
        return -EINVAL;
    return part_guid_parse(s_gpt_well_known[type], out);
}

const char *part_mbr_type_name(uint8_t type)
{
    switch (type) {
    case 0x00:
        return "Empty";
    case 0x01:
        return "FAT12";
    case 0x02:
        return "XENIX root";
    case 0x03:
        return "XENIX data";
    case 0x04:
        return "FAT16 <32M";
    case 0x05:
        return "Extended";
    case 0x06:
        return "FAT16";
    case 0x07:
        return "NTFS/exFAT";
    case 0x08:
        return "AIX boot";
    case 0x09:
        return "AIX data";
    case 0x0A:
        return "OS/2 boot manager";
    case 0x0B:
        return "FAT32 CHS";
    case 0x0C:
        return "FAT32 LBA";
    case 0x0E:
        return "FAT16 LBA";
    case 0x0F:
        return "Extended LBA";
    case 0x11:
        return "FAT12 hidden";
    case 0x12:
        return "Compaq diagnostics";
    case 0x14:
        return "FAT16 <32M hidden";
    case 0x16:
        return "FAT16 hidden";
    case 0x17:
        return "NTFS hidden";
    case 0x1B:
        return "FAT32 hidden";
    case 0x1C:
        return "FAT32 LBA hidden";
    case 0x1E:
        return "FAT16 LBA hidden";
    case 0x82:
        return "Linux swap";
    case 0x83:
        return "Linux";
    case 0x84:
        return "Hibernation";
    case 0x85:
        return "Linux extended";
    case 0x86:
        return "NTFS volume set";
    case 0x87:
        return "NTFS striped";
    case 0x8E:
        return "Linux LVM";
    case 0x9F:
        return "BSD/OS";
    case 0xA5:
        return "FreeBSD";
    case 0xA6:
        return "OpenBSD";
    case 0xA8:
        return "NetBSD";
    case 0xA9:
        return "BSD/OS ITS";
    case 0xAB:
        return "Mac OS boot";
    case 0xAF:
        return "HFS/HFS+";
    case 0xB7:
        return "BSDI fs";
    case 0xBE:
        return "Solaris boot";
    case 0xC7:
        return "Syrinx";
    case 0xEE:
        return "GPT protective";
    case 0xEF:
        return "EFI system";
    case 0xFB:
        return "VMware";
    case 0xFC:
        return "VMware swap";
    case 0xFD:
        return "Linux RAID";
    case 0xFE:
        return "Windows RE";
    case 0xFF:
        return "Xenix BBT";
    default:
        return "Unknown";
    }
}

const char *part_scheme_name(int scheme)
{
    switch (scheme) {
    case PART_SCHEME_MBR:
        return "mbr";
    case PART_SCHEME_GPT:
        return "gpt";
    default:
        return "none";
    }
}

int part_format_name(disk_t *disk, int index, char *buf, size_t size)
{
    if (!disk || !buf || size == 0)
        return -EINVAL;
    size_t len = strlen(disk->name);
    bool ends_digit = len > 0 && disk->name[len - 1] >= '0' &&
                      disk->name[len - 1] <= '9';
    if (index <= 0)
        return snprintf(buf, size, "%s", disk->name);
    if (ends_digit)
        return snprintf(buf, size, "%sp%d", disk->name, index);
    return snprintf(buf, size, "%s%d", disk->name, index);
}

static bool gpt_entries_area_ok(const struct part_table_info *info)
{
    if (info->gpt_entry_size < 128 || info->gpt_entry_size > 4096)
        return false;
    if (info->gpt_num_entries == 0 || info->gpt_num_entries > PART_GPT_MAX_ENTRIES)
        return false;
    unsigned __int128 bytes = (unsigned __int128)info->gpt_num_entries *
                              info->gpt_entry_size;
    unsigned __int128 start = (unsigned __int128)info->gpt_entries_lba *
                              info->sector_size;
    unsigned __int128 total = (unsigned __int128)info->total_sectors *
                              info->sector_size;
    if (start > total || bytes > total - start)
        return false;
    return true;
}

static bool gpt_header_crc_ok(uint8_t *hdr, uint32_t ss)
{
    uint32_t header_size = rd32(hdr + 12);
    if (header_size < PART_GPT_HEADER_SIZE || header_size > ss)
        header_size = PART_GPT_HEADER_SIZE;
    uint32_t stored = rd32(hdr + 16);
    uint8_t saved[4];
    memcpy(saved, hdr + 16, 4);
    memset(hdr + 16, 0, 4);
    uint32_t computed = crc32_compute(hdr, header_size);
    memcpy(hdr + 16, saved, 4);
    return computed == stored;
}

static int gpt_entries_crc(disk_t *disk, const struct part_table_info *info,
                           uint64_t entries_lba, uint32_t *crc_out)
{
    uint32_t ss = info->sector_size;
    uint8_t *buf = malloc(ss);
    if (!buf)
        return -ENOMEM;
    uint64_t total_bytes = (uint64_t)info->gpt_num_entries *
                           info->gpt_entry_size;
    uint64_t off = entries_lba * ss;
    uint32_t state = 0xFFFFFFFFu;
    uint64_t done = 0;
    int err = 0;
    while (done < total_bytes) {
        uint64_t chunk = total_bytes - done;
        size_t want = ss;
        if (chunk < ss)
            want = (size_t)chunk;
        err = read_bytes_at(disk, off + done, buf, want);
        if (err)
            break;
        state = crc32_update(state, buf, want);
        done += want;
    }
    free(buf);
    if (err)
        return err;
    *crc_out = state ^ 0xFFFFFFFFu;
    return 0;
}

static int fill_info(disk_t *disk, struct part_table_info *info)
{
    memset(info, 0, sizeof(*info));
    info->disk = disk;
    uint32_t ss = sector_size_of(disk);
    if (ss == 0 || ss > PART_MAX_SECTOR_SIZE)
        return -EINVAL;
    info->sector_size = ss;
    info->total_sectors = total_sectors_of(disk, ss);
    uint8_t *sec0 = malloc(ss);
    if (!sec0)
        return -ENOMEM;
    int err = read_sector(disk, ss, 0, sec0);
    if (err) {
        free(sec0);
        return err;
    }
    info->has_mbr_signature = sec0[510] == 0x55 && sec0[511] == 0xAA;
    if (info->has_mbr_signature)
        info->mbr_disk_signature = rd32(sec0 + 440);
    for (int i = 0; i < PART_MBR_MAX_PRIMARY; i++) {
        if (sec0[446 + i * 16 + 4] == 0xEE)
            info->has_protective_entry = true;
    }
    free(sec0);
    if (info->has_protective_entry && info->total_sectors >= 2) {
        uint8_t *hdr = malloc(ss);
        if (!hdr)
            return -ENOMEM;
        err = read_sector(disk, ss, 1, hdr);
        if (!err && !memcmp(hdr, "EFI PART", 8)) {
            info->scheme = PART_SCHEME_GPT;
            info->gpt_revision = rd32(hdr + 8);
            info->gpt_my_lba = rd64(hdr + 24);
            info->gpt_backup_lba = rd64(hdr + 32);
            info->gpt_first_usable = rd64(hdr + 40);
            info->gpt_last_usable = rd64(hdr + 48);
            memcpy(info->gpt_disk_guid, hdr + 56, PART_GUID_SIZE);
            info->gpt_entries_lba = rd64(hdr + 72);
            info->gpt_num_entries = rd32(hdr + 80);
            info->gpt_entry_size = rd32(hdr + 84);
            info->gpt_entries_crc = rd32(hdr + 88);
            info->gpt_stored_entries_crc = info->gpt_entries_crc;
            info->gpt_header_crc = rd32(hdr + 16);
            info->gpt_header_valid = gpt_header_crc_ok(hdr, ss);
            if (info->gpt_header_valid && info->gpt_backup_lba > 0 &&
                info->gpt_backup_lba < info->total_sectors) {
                uint8_t *bh = malloc(ss);
                if (bh) {
                    if (read_sector(disk, ss, info->gpt_backup_lba, bh) == 0 &&
                        !memcmp(bh, "EFI PART", 8))
                        info->gpt_backup_valid = gpt_header_crc_ok(bh, ss);
                    free(bh);
                }
            }
            if (info->gpt_header_valid && gpt_entries_area_ok(info)) {
                uint32_t computed = 0;
                if (gpt_entries_crc(disk, info, info->gpt_entries_lba,
                                    &computed) == 0)
                    info->gpt_entries_crc_valid =
                        computed == info->gpt_entries_crc;
            }
        }
        free(hdr);
    }
    if (info->scheme == PART_SCHEME_NONE && info->has_mbr_signature)
        info->scheme = PART_SCHEME_MBR;
    return 0;
}

static void fill_entry_common(struct part_entry *e, disk_t *disk, uint32_t ss,
                              int index, int slot, bool is_logical)
{
    (void)ss;
    memset(e, 0, sizeof(*e));
    e->index = index;
    e->slot = slot;
    e->is_logical = is_logical;
    part_format_name(disk, index, e->name, sizeof(e->name));
}

static void utf16_to_ascii(const uint8_t *name_bytes, size_t max_units,
                           char *out, size_t out_size)
{
    size_t o = 0;
    for (size_t i = 0; i < max_units; i++) {
        uint16_t unit = rd16(name_bytes + i * 2);
        if (unit == 0)
            break;
        if (o + 1 >= out_size)
            break;
        out[o++] = unit < 128 ? (char)unit : '?';
    }
    out[o] = '\0';
}

static int collect_mbr(disk_t *disk, const struct part_table_info *info,
                       struct part_entry *out, int max)
{
    uint32_t ss = info->sector_size;
    uint8_t *sec = malloc(ss);
    if (!sec)
        return -ENOMEM;
    int err = read_sector(disk, ss, 0, sec);
    if (err) {
        free(sec);
        return err;
    }
    int count = 0;
    uint64_t containers[PART_MBR_MAX_PRIMARY];
    int ncontainers = 0;
    for (int i = 0; i < PART_MBR_MAX_PRIMARY; i++) {
        const uint8_t *e = sec + 446 + i * 16;
        uint8_t type = e[4];
        uint32_t lba = rd32(e + 8);
        uint32_t sectors = rd32(e + 12);
        if (!type || !sectors)
            continue;
        if (is_extended_type(type) && ncontainers < PART_MBR_MAX_PRIMARY)
            containers[ncontainers++] = lba;
        if (out && count < max) {
            struct part_entry *slot_e = &out[count];
            fill_entry_common(slot_e, disk, ss, i + 1, i + 1, false);
            slot_e->first_lba = lba;
            slot_e->sectors = sectors;
            slot_e->last_lba = lba + sectors - 1;
            slot_e->offset_bytes = slot_e->first_lba * ss;
            slot_e->size_bytes = slot_e->sectors * ss;
            slot_e->mbr_type = type;
            slot_e->bootable = e[0] == 0x80;
        }
        count++;
    }
    int next_index = 5;
    for (int c = 0; c < ncontainers; c++) {
        uint64_t container_first = containers[c];
        uint64_t ebr_lba = container_first;
        for (int step = 0; step < PART_MAX_EBR_CHAIN; step++) {
            if (ebr_lba == 0 || ebr_lba >= info->total_sectors)
                break;
            err = read_sector(disk, ss, ebr_lba, sec);
            if (err)
                break;
            if (sec[510] != 0x55 || sec[511] != 0xAA)
                break;
            const uint8_t *e0 = sec + 446;
            const uint8_t *e1 = sec + 446 + 16;
            uint8_t ltype = e0[4];
            uint32_t lrel = rd32(e0 + 8);
            uint32_t lsec = rd32(e0 + 12);
            if (ltype && lsec) {
                if (out && count < max) {
                    struct part_entry *le = &out[count];
                    fill_entry_common(le, disk, ss, next_index, 0, true);
                    le->first_lba = ebr_lba + lrel;
                    le->sectors = lsec;
                    le->last_lba = le->first_lba + lsec - 1;
                    le->offset_bytes = le->first_lba * ss;
                    le->size_bytes = le->sectors * ss;
                    le->mbr_type = ltype;
                    le->bootable = e0[0] == 0x80;
                }
                count++;
                next_index++;
            }
            uint8_t ntype = e1[4];
            uint32_t nrel = rd32(e1 + 8);
            uint32_t nsec = rd32(e1 + 12);
            if (!is_extended_type(ntype) || !nsec)
                break;
            uint64_t next_ebr = container_first + nrel;
            if (next_ebr <= ebr_lba)
                break;
            ebr_lba = next_ebr;
        }
    }
    free(sec);
    return count;
}

static int collect_gpt(disk_t *disk, const struct part_table_info *info,
                       struct part_entry *out, int max)
{
    if (!gpt_entries_area_ok(info))
        return 0;
    uint32_t ss = info->sector_size;
    uint32_t entry_size = info->gpt_entry_size;
    uint8_t *ent = malloc(entry_size);
    if (!ent)
        return -ENOMEM;
    int count = 0;
    int seq = 0;
    for (uint32_t i = 0; i < info->gpt_num_entries; i++) {
        uint64_t off = info->gpt_entries_lba * ss + (uint64_t)i * entry_size;
        int err = read_bytes_at(disk, off, ent, entry_size);
        if (err) {
            free(ent);
            return err;
        }
        if (part_guid_is_zero(ent))
            continue;
        uint64_t first = rd64(ent + 32);
        uint64_t last = rd64(ent + 40);
        seq++;
        if (last < first || first == 0)
            continue;
        if (out && count < max) {
            struct part_entry *e = &out[count];
            fill_entry_common(e, disk, ss, seq, (int)i + 1, false);
            e->first_lba = first;
            e->last_lba = last;
            e->sectors = last - first + 1;
            e->offset_bytes = first * ss;
            e->size_bytes = e->sectors * ss;
            e->mbr_type = 0xEE;
            e->gpt_attrs = rd64(ent + 48);
            memcpy(e->type_guid, ent, PART_GUID_SIZE);
            memcpy(e->unique_guid, ent + 16, PART_GUID_SIZE);
            size_t units = (entry_size - 56) / 2;
            size_t cap = sizeof(e->label) - 1;
            if (units > cap)
                units = cap;
            utf16_to_ascii(ent + 56, units, e->label, sizeof(e->label));
        }
        count++;
    }
    free(ent);
    return count;
}

static int collect_entries(disk_t *disk, const struct part_table_info *info,
                           struct part_entry *out, int max)
{
    if (info->scheme == PART_SCHEME_GPT)
        return collect_gpt(disk, info, out, max);
    if (info->scheme == PART_SCHEME_MBR)
        return collect_mbr(disk, info, out, max);
    return 0;
}

void partservice_init(void)
{
}

int part_read_table(disk_t *disk, struct part_table_info *out)
{
    if (!disk || !out)
        return -EINVAL;
    int err = fill_info(disk, out);
    if (err)
        return err;
    int count = collect_entries(disk, out, NULL, 0);
    if (count < 0)
        return count;
    out->partition_count = count;
    return 0;
}

int part_scheme_of(disk_t *disk)
{
    if (!disk)
        return -EINVAL;
    struct part_table_info info;
    int err = fill_info(disk, &info);
    if (err)
        return err;
    return (int)info.scheme;
}

/* Кэш таблицы разделов: part_list дёргается из devfs_iterate на каждый
 * ls /dev, и без кэша каждое перечисление читало таблицу с железа
 * (USB MSC - через mailbox xHCI-потока: системный зависон). */
#define PART_CACHE_SLOTS 8
#define PART_CACHE_MAX 32

struct part_cache_slot {
    char name[32];
    int count;
    bool valid;
    struct part_entry entries[PART_CACHE_MAX];
};

static struct part_cache_slot s_part_cache[PART_CACHE_SLOTS];

static struct part_cache_slot *part_cache_slot_for(const char *name,
                                                   bool create)
{
    struct part_cache_slot *free_slot = NULL;
    for (int i = 0; i < PART_CACHE_SLOTS; i++) {
        struct part_cache_slot *s = &s_part_cache[i];
        if (s->valid && !strcmp(s->name, name))
            return s;
        if (!s->valid && !free_slot)
            free_slot = s;
    }
    if (create && free_slot) {
        memset(free_slot, 0, sizeof(*free_slot));
        strncpy(free_slot->name, name, sizeof(free_slot->name) - 1);
        return free_slot;
    }
    return NULL;
}

void part_cache_invalidate(const char *disk_name)
{
    if (!disk_name)
        return;
    struct part_cache_slot *s = part_cache_slot_for(disk_name, false);
    if (s)
        s->valid = false;
}

int part_list(disk_t *disk, struct part_entry *out, int max)
{
    if (!disk || max < 0)
        return -EINVAL;
    if (max > 0 && !out)
        return -EINVAL;
    struct part_cache_slot *slot = part_cache_slot_for(disk->name, true);
    if (slot && slot->valid) {
        int n = slot->count < max ? slot->count : max;
        if (n > 0)
            memcpy(out, slot->entries, (size_t)n * sizeof(*out));
        return n;
    }
    struct part_table_info info;
    int err = fill_info(disk, &info);
    if (err)
        return err;
    if (info.scheme == PART_SCHEME_NONE)
        return 0;
    if (slot) {
        int n = collect_entries(disk, &info, slot->entries, PART_CACHE_MAX);
        if (n < 0)
            return n;
        slot->count = n;
        slot->valid = true;
        int m = n < max ? n : max;
        if (m > 0)
            memcpy(out, slot->entries, (size_t)m * sizeof(*out));
        return m;
    }
    return collect_entries(disk, &info, out, max);
}

static int list_all(disk_t *disk, struct part_entry **out,
                    struct part_table_info *info_out)
{
    struct part_table_info info;
    int err = fill_info(disk, &info);
    if (err)
        return err;
    int cap;
    if (info.scheme == PART_SCHEME_GPT) {
        cap = (int)info.gpt_num_entries;
        if (cap < 1)
            cap = 1;
        if (cap > (int)PART_GPT_MAX_ENTRIES)
            cap = (int)PART_GPT_MAX_ENTRIES;
    } else {
        cap = 256;
    }
    struct part_entry *arr = calloc((size_t)cap, sizeof(*arr));
    if (!arr)
        return -ENOMEM;
    int count = collect_entries(disk, &info, arr, cap);
    if (count < 0) {
        free(arr);
        return count;
    }
    if (info_out)
        *info_out = info;
    *out = arr;
    return count;
}

int part_count(disk_t *disk)
{
    if (!disk)
        return -EINVAL;
    struct part_table_info info;
    int err = fill_info(disk, &info);
    if (err)
        return err;
    return collect_entries(disk, &info, NULL, 0);
}

int part_get_by_index(disk_t *disk, int index, struct part_entry *out)
{
    if (!disk || !out || index <= 0)
        return -EINVAL;
    struct part_entry *arr = NULL;
    int count = list_all(disk, &arr, NULL);
    if (count < 0)
        return count;
    int result = -ENOENT;
    for (int i = 0; i < count; i++) {
        if (arr[i].index == index) {
            *out = arr[i];
            result = 0;
            break;
        }
    }
    free(arr);
    return result;
}

int part_get_by_slot(disk_t *disk, int slot, struct part_entry *out)
{
    if (!disk || !out || slot <= 0)
        return -EINVAL;
    struct part_entry *arr = NULL;
    int count = list_all(disk, &arr, NULL);
    if (count < 0)
        return count;
    int result = -ENOENT;
    for (int i = 0; i < count; i++) {
        if (arr[i].slot == slot) {
            *out = arr[i];
            result = 0;
            break;
        }
    }
    free(arr);
    return result;
}

int part_find_by_mbr_type(disk_t *disk, uint8_t type, struct part_entry *out)
{
    if (!disk || !out)
        return -EINVAL;
    struct part_entry *arr = NULL;
    int count = list_all(disk, &arr, NULL);
    if (count < 0)
        return count;
    int result = -ENOENT;
    for (int i = 0; i < count; i++) {
        if (arr[i].mbr_type == type) {
            *out = arr[i];
            result = 0;
            break;
        }
    }
    free(arr);
    return result;
}

int part_find_by_type_guid(disk_t *disk, const uint8_t guid[PART_GUID_SIZE],
                           struct part_entry *out)
{
    if (!disk || !out || !guid)
        return -EINVAL;
    struct part_entry *arr = NULL;
    int count = list_all(disk, &arr, NULL);
    if (count < 0)
        return count;
    int result = -ENOENT;
    for (int i = 0; i < count; i++) {
        if (part_guid_equal(arr[i].type_guid, guid)) {
            *out = arr[i];
            result = 0;
            break;
        }
    }
    free(arr);
    return result;
}

int part_find_by_label(disk_t *disk, const char *label,
                       struct part_entry *out)
{
    if (!disk || !out || !label)
        return -EINVAL;
    struct part_entry *arr = NULL;
    int count = list_all(disk, &arr, NULL);
    if (count < 0)
        return count;
    int result = -ENOENT;
    for (int i = 0; i < count; i++) {
        if (!strcmp(arr[i].label, label)) {
            *out = arr[i];
            result = 0;
            break;
        }
    }
    free(arr);
    return result;
}

static bool all_digits_str(const char *s)
{
    if (!*s)
        return false;
    for (; *s; s++) {
        if (*s < '0' || *s > '9')
            return false;
    }
    return true;
}

static int parse_int_str(const char *s)
{
    int v = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s - '0');
        s++;
    }
    return v;
}

int part_parse_dev_name(const char *name, disk_t **disk_out, int *part_out)
{
    if (!name || !disk_out || !part_out)
        return -EINVAL;
    if (!strncmp(name, "/dev/", 5))
        name += 5;
    disk_t *whole = disk_get_by_name(name);
    if (whole) {
        *disk_out = whole;
        *part_out = 0;
        return 0;
    }
    disk_t *best = NULL;
    int best_part = 0;
    size_t best_len = 0;
    for (uint32_t i = 1; i <= disk_get_count(); i++) {
        disk_t *d = disk_get_by_id(i);
        if (!d)
            continue;
        size_t dl = strlen(d->name);
        if (strncmp(name, d->name, dl) != 0)
            continue;
        const char *rest = name + dl;
        int part = -1;
        if (all_digits_str(rest))
            part = parse_int_str(rest);
        else if (rest[0] == 'p' && all_digits_str(rest + 1))
            part = parse_int_str(rest + 1);
        if (part > 0 && dl > best_len) {
            best = d;
            best_part = part;
            best_len = dl;
        }
    }
    if (!best)
        return -ENODEV;
    struct part_entry probe;
    int err = part_get_by_index(best, best_part, &probe);
    if (err)
        return -ENODEV;
    *disk_out = best;
    *part_out = best_part;
    return 0;
}

int part_resolve_name(const char *name, disk_t **disk_out,
                      struct part_entry *out)
{
    disk_t *disk = NULL;
    int part = 0;
    int err = part_parse_dev_name(name, &disk, &part);
    if (err)
        return err;
    if (disk_out)
        *disk_out = disk;
    if (!out)
        return 0;
    if (part == 0) {
        uint32_t ss = sector_size_of(disk);
        memset(out, 0, sizeof(*out));
        out->index = 0;
        out->slot = 0;
        out->first_lba = 0;
        out->sectors = total_sectors_of(disk, ss);
        out->last_lba = out->sectors ? out->sectors - 1 : 0;
        out->offset_bytes = 0;
        out->size_bytes = disk->capacity_bytes ? disk->capacity_bytes
                                               : out->sectors * ss;
        strncpy(out->name, disk->name, sizeof(out->name) - 1);
        return 0;
    }
    return part_get_by_index(disk, part, out);
}

int part_get_block(const char *path, disk_t **disk_out,
                   uint64_t *offset_out, uint64_t *size_out)
{
    if (!path || !*path)
        return -EINVAL;
    if (!strcmp(path, "/dev"))
        return -EINVAL;
    struct part_entry entry;
    disk_t *disk = NULL;
    int err = part_resolve_name(path, &disk, &entry);
    if (err)
        return err;
    if (disk_out)
        *disk_out = disk;
    if (offset_out)
        *offset_out = entry.offset_bytes;
    if (size_out)
        *size_out = entry.size_bytes;
    return 0;
}

int part_verify_gpt(disk_t *disk)
{
    if (!disk)
        return -EINVAL;
    struct part_table_info info;
    int err = fill_info(disk, &info);
    if (err)
        return err;
    if (info.scheme != PART_SCHEME_GPT)
        return -ENODEV;
    if (!info.gpt_header_valid || !info.gpt_backup_valid ||
        !info.gpt_entries_crc_valid)
        return -EIO;
    return 0;
}

static int read_mbr_sector(disk_t *disk, uint32_t ss, uint8_t **buf_out)
{
    uint8_t *buf = malloc(ss);
    if (!buf)
        return -ENOMEM;
    memset(buf, 0, ss);
    int err = read_sector(disk, ss, 0, buf);
    if (err) {
        free(buf);
        return err;
    }
    *buf_out = buf;
    return 0;
}

int part_write_mbr_entry(disk_t *disk, int slot, bool bootable, uint8_t type,
                         uint64_t first_lba, uint64_t sectors)
{
    if (!disk)
        return -EINVAL;
    if (slot < 1 || slot > PART_MBR_MAX_PRIMARY)
        return -EINVAL;
    if (disk->read_only)
        return -EROFS;
    uint32_t ss = sector_size_of(disk);
    uint64_t total = total_sectors_of(disk, ss);
    if (type == 0 || sectors == 0)
        return -EINVAL;
    if (first_lba + sectors > 0x100000000ULL)
        return -EFBIG;
    if (total && (first_lba >= total || sectors > total - first_lba))
        return -ENOSPC;
    uint8_t *sec = NULL;
    int err = read_mbr_sector(disk, ss, &sec);
    if (err)
        return err;
    uint8_t *e = sec + 446 + (slot - 1) * 16;
    e[0] = bootable ? 0x80 : 0x00;
    e[1] = 0xFF;
    e[2] = 0xFF;
    e[3] = 0xFF;
    e[4] = type;
    e[5] = 0xFF;
    e[6] = 0xFF;
    e[7] = 0xFF;
    wr32(e + 8, (uint32_t)first_lba);
    wr32(e + 12, (uint32_t)sectors);
    sec[510] = 0x55;
    sec[511] = 0xAA;
    err = write_sector(disk, ss, 0, sec);
    free(sec);
    if (err)
        return err;
    if (disk_flush(disk) != 0)
        return -EIO;
    return 0;
}

int part_clear_mbr_entry(disk_t *disk, int slot)
{
    if (!disk)
        return -EINVAL;
    if (slot < 1 || slot > PART_MBR_MAX_PRIMARY)
        return -EINVAL;
    if (disk->read_only)
        return -EROFS;
    uint32_t ss = sector_size_of(disk);
    uint8_t *sec = NULL;
    int err = read_mbr_sector(disk, ss, &sec);
    if (err)
        return err;
    memset(sec + 446 + (slot - 1) * 16, 0, 16);
    err = write_sector(disk, ss, 0, sec);
    free(sec);
    if (err)
        return err;
    if (disk_flush(disk) != 0)
        return -EIO;
    return 0;
}

int part_format_mbr(disk_t *disk)
{
    if (!disk)
        return -EINVAL;
    if (disk->read_only)
        return -EROFS;
    uint32_t ss = sector_size_of(disk);
    uint8_t *sec = calloc(1, ss);
    if (!sec)
        return -ENOMEM;
    sec[510] = 0x55;
    sec[511] = 0xAA;
    int err = write_sector(disk, ss, 0, sec);
    free(sec);
    if (err)
        return err;
    if (disk_flush(disk) != 0)
        return -EIO;
    return 0;
}

static int zero_range_bytes(disk_t *disk, uint32_t ss, uint64_t off,
                            uint64_t len)
{
    uint8_t *buf = calloc(1, ss);
    if (!buf)
        return -ENOMEM;
    int err = 0;
    uint64_t done = 0;
    while (done < len) {
        uint64_t chunk = len - done;
        size_t want = ss;
        if (chunk < ss)
            want = (size_t)chunk;
        err = write_bytes_at(disk, off + done, buf, want);
        if (err)
            break;
        done += want;
    }
    free(buf);
    return err;
}

static void build_gpt_header(uint8_t *hdr, uint32_t ss, uint64_t my_lba,
                             uint64_t alt_lba, uint64_t first_usable,
                             uint64_t last_usable,
                             const uint8_t disk_guid[PART_GUID_SIZE],
                             uint64_t entries_lba, uint32_t num_entries,
                             uint32_t entry_size, uint32_t entries_crc)
{
    memset(hdr, 0, ss);
    memcpy(hdr, "EFI PART", 8);
    wr32(hdr + 8, 0x00010000u);
    wr32(hdr + 12, PART_GPT_HEADER_SIZE);
    wr64(hdr + 24, my_lba);
    wr64(hdr + 32, alt_lba);
    wr64(hdr + 40, first_usable);
    wr64(hdr + 48, last_usable);
    memcpy(hdr + 56, disk_guid, PART_GUID_SIZE);
    wr64(hdr + 72, entries_lba);
    wr32(hdr + 80, num_entries);
    wr32(hdr + 84, entry_size);
    wr32(hdr + 88, entries_crc);
    wr32(hdr + 16, 0);
    (void)my_lba;
}

static void finalize_gpt_header_crc(uint8_t *hdr)
{
    wr32(hdr + 16, 0);
    uint32_t crc = crc32_compute(hdr, PART_GPT_HEADER_SIZE);
    wr32(hdr + 16, crc);
}

int part_format_gpt(disk_t *disk)
{
    if (!disk)
        return -EINVAL;
    if (disk->read_only)
        return -EROFS;
    uint32_t ss = sector_size_of(disk);
    uint64_t total = total_sectors_of(disk, ss);
    uint32_t num_entries = PART_GPT_DEFAULT_ENTRIES;
    uint32_t entry_size = PART_GPT_DEFAULT_ENTRY_SIZE;
    uint64_t entries_bytes = (uint64_t)num_entries * entry_size;
    uint64_t entries_sectors = (entries_bytes + ss - 1) / ss;
    if (total < 2 + entries_sectors * 2 + 2)
        return -ENOSPC;
    uint64_t backup_lba = total - 1;
    uint64_t backup_entries_lba = backup_lba - entries_sectors;
    uint64_t last_usable = backup_entries_lba - 1;
    uint64_t first_usable = 2 + entries_sectors;
    uint8_t disk_guid[PART_GUID_SIZE];
    gen_guid(disk, 0x47505431ULL, disk_guid);
    uint8_t *zeros = calloc(1, ss);
    if (!zeros)
        return -ENOMEM;
    uint32_t state = 0xFFFFFFFFu;
    uint64_t done = 0;
    while (done < entries_bytes) {
        uint64_t chunk = entries_bytes - done;
        size_t want = ss;
        if (chunk < ss)
            want = (size_t)chunk;
        state = crc32_update(state, zeros, want);
        done += want;
    }
    uint32_t entries_crc = state ^ 0xFFFFFFFFu;
    free(zeros);
    uint8_t *sec0 = calloc(1, ss);
    uint8_t *hdr = calloc(1, ss);
    uint8_t *bhdr = calloc(1, ss);
    if (!sec0 || !hdr || !bhdr) {
        free(sec0);
        free(hdr);
        free(bhdr);
        return -ENOMEM;
    }
    sec0[446] = 0x00;
    sec0[447] = 0x00;
    sec0[448] = 0x02;
    sec0[449] = 0x00;
    sec0[450] = 0xEE;
    sec0[451] = 0xFF;
    sec0[452] = 0xFF;
    sec0[453] = 0xFF;
    wr32(sec0 + 446 + 8, 1);
    uint64_t prot_sectors = total - 1;
    if (prot_sectors > 0xFFFFFFFFu)
        prot_sectors = 0xFFFFFFFFu;
    wr32(sec0 + 446 + 12, (uint32_t)prot_sectors);
    sec0[510] = 0x55;
    sec0[511] = 0xAA;
    build_gpt_header(hdr, ss, 1, backup_lba, first_usable, last_usable,
                     disk_guid, 2, num_entries, entry_size, entries_crc);
    finalize_gpt_header_crc(hdr);
    build_gpt_header(bhdr, ss, backup_lba, 1, first_usable, last_usable,
                     disk_guid, backup_entries_lba, num_entries, entry_size,
                     entries_crc);
    finalize_gpt_header_crc(bhdr);
    int err = write_sector(disk, ss, 0, sec0);
    if (!err)
        err = write_sector(disk, ss, 1, hdr);
    if (!err)
        err = zero_range_bytes(disk, ss, 2 * (uint64_t)ss, entries_bytes);
    if (!err)
        err = zero_range_bytes(disk, ss, backup_entries_lba * ss,
                               entries_bytes);
    if (!err)
        err = write_sector(disk, ss, backup_lba, bhdr);
    free(sec0);
    free(hdr);
    free(bhdr);
    if (err)
        return err;
    if (disk_flush(disk) != 0)
        return -EIO;
    return 0;
}

static int gpt_patch_header_crcs(disk_t *disk, uint32_t ss, uint64_t lba,
                                 uint32_t entries_crc)
{
    uint8_t *hdr = malloc(ss);
    if (!hdr)
        return -ENOMEM;
    int err = read_sector(disk, ss, lba, hdr);
    if (!err) {
        wr32(hdr + 88, entries_crc);
        finalize_gpt_header_crc(hdr);
        err = write_sector(disk, ss, lba, hdr);
    }
    free(hdr);
    return err;
}

static int gpt_update_crcs(disk_t *disk, const struct part_table_info *info)
{
    uint32_t ss = info->sector_size;
    uint32_t crc = 0;
    int err = gpt_entries_crc(disk, info, info->gpt_entries_lba, &crc);
    if (err)
        return err;
    err = gpt_patch_header_crcs(disk, ss, 1, crc);
    if (err)
        return err;
    uint8_t *bh = malloc(ss);
    if (!bh)
        return -ENOMEM;
    err = read_sector(disk, ss, info->gpt_backup_lba, bh);
    if (err) {
        free(bh);
        return err;
    }
    uint64_t backup_entries_lba = rd64(bh + 72);
    free(bh);
    uint32_t bcrc = 0;
    err = gpt_entries_crc(disk, info, backup_entries_lba, &bcrc);
    if (err)
        return err;
    err = gpt_patch_header_crcs(disk, ss, info->gpt_backup_lba, bcrc);
    if (err)
        return err;
    return 0;
}

static void label_to_utf16(const char *label, uint8_t *out, size_t out_bytes)
{
    size_t max_units = out_bytes / 2;
    size_t i = 0;
    if (label) {
        while (label[i] && i < max_units) {
            wr16(out + i * 2, (uint16_t)(uint8_t)label[i]);
            i++;
        }
    }
    while (i < max_units) {
        wr16(out + i * 2, 0);
        i++;
    }
}

static int gpt_load_info(disk_t *disk, struct part_table_info *info)
{
    int err = fill_info(disk, info);
    if (err)
        return err;
    if (info->scheme != PART_SCHEME_GPT)
        return -ENODEV;
    if (!gpt_entries_area_ok(info))
        return -EIO;
    return 0;
}

static int gpt_backup_entries_lba(disk_t *disk, const struct part_table_info *info,
                                  uint64_t *out)
{
    uint32_t ss = info->sector_size;
    uint8_t *bh = malloc(ss);
    if (!bh)
        return -ENOMEM;
    int err = read_sector(disk, ss, info->gpt_backup_lba, bh);
    if (err) {
        free(bh);
        return err;
    }
    *out = rd64(bh + 72);
    free(bh);
    return 0;
}

static int gpt_write_entry_both(disk_t *disk, const struct part_table_info *info,
                                int slot, const uint8_t *entry)
{
    uint32_t ss = info->sector_size;
    uint32_t entry_size = info->gpt_entry_size;
    uint64_t primary_off = info->gpt_entries_lba * ss +
                           (uint64_t)(slot - 1) * entry_size;
    int err = write_bytes_at(disk, primary_off, entry, entry_size);
    if (err)
        return err;
    uint64_t backup_lba = 0;
    err = gpt_backup_entries_lba(disk, info, &backup_lba);
    if (err)
        return err;
    uint64_t backup_off = backup_lba * ss + (uint64_t)(slot - 1) * entry_size;
    return write_bytes_at(disk, backup_off, entry, entry_size);
}

static int gpt_read_entry(disk_t *disk, const struct part_table_info *info,
                          int slot, uint8_t *entry)
{
    uint32_t ss = info->sector_size;
    uint64_t off = info->gpt_entries_lba * ss +
                   (uint64_t)(slot - 1) * info->gpt_entry_size;
    return read_bytes_at(disk, off, entry, info->gpt_entry_size);
}

int part_gpt_add(disk_t *disk, uint64_t first_lba, uint64_t last_lba,
                 const uint8_t type_guid[PART_GUID_SIZE],
                 const uint8_t unique_guid[PART_GUID_SIZE],
                 const char *label, uint64_t attrs, int *slot_out)
{
    if (!disk || !type_guid)
        return -EINVAL;
    if (disk->read_only)
        return -EROFS;
    if (part_guid_is_zero(type_guid))
        return -EINVAL;
    struct part_table_info info;
    int err = gpt_load_info(disk, &info);
    if (err)
        return err;
    if (first_lba < info.gpt_first_usable || last_lba > info.gpt_last_usable ||
        last_lba < first_lba)
        return -EINVAL;
    uint32_t entry_size = info.gpt_entry_size;
    uint8_t *ent = malloc(entry_size);
    if (!ent)
        return -ENOMEM;
    int free_slot = -1;
    for (uint32_t i = 0; i < info.gpt_num_entries; i++) {
        err = read_bytes_at(disk, info.gpt_entries_lba * info.sector_size +
                                      (uint64_t)i * entry_size,
                            ent, entry_size);
        if (err) {
            free(ent);
            return err;
        }
        if (part_guid_is_zero(ent)) {
            if (free_slot < 0)
                free_slot = (int)i + 1;
            continue;
        }
        uint64_t ef = rd64(ent + 32);
        uint64_t el = rd64(ent + 40);
        if (first_lba <= el && ef <= last_lba) {
            free(ent);
            return -EEXIST;
        }
    }
    if (free_slot < 0) {
        free(ent);
        return -ENOSPC;
    }
    memset(ent, 0, entry_size);
    memcpy(ent, type_guid, PART_GUID_SIZE);
    if (unique_guid && !part_guid_is_zero(unique_guid))
        memcpy(ent + 16, unique_guid, PART_GUID_SIZE);
    else
        gen_guid(disk, first_lba ^ (last_lba << 1) ^ 0x50415254ULL, ent + 16);
    wr64(ent + 32, first_lba);
    wr64(ent + 40, last_lba);
    wr64(ent + 48, attrs);
    label_to_utf16(label, ent + 56, entry_size - 56);
    err = gpt_write_entry_both(disk, &info, free_slot, ent);
    free(ent);
    if (err)
        return err;
    err = gpt_update_crcs(disk, &info);
    if (err)
        return err;
    if (disk_flush(disk) != 0)
        return -EIO;
    if (slot_out)
        *slot_out = free_slot;
    return 0;
}

int part_gpt_remove(disk_t *disk, int slot)
{
    if (!disk)
        return -EINVAL;
    if (disk->read_only)
        return -EROFS;
    struct part_table_info info;
    int err = gpt_load_info(disk, &info);
    if (err)
        return err;
    if (slot < 1 || (uint32_t)slot > info.gpt_num_entries)
        return -EINVAL;
    uint8_t *ent = calloc(1, info.gpt_entry_size);
    if (!ent)
        return -ENOMEM;
    err = read_bytes_at(disk, info.gpt_entries_lba * info.sector_size +
                                  (uint64_t)(slot - 1) * info.gpt_entry_size,
                        ent, info.gpt_entry_size);
    if (err) {
        free(ent);
        return err;
    }
    if (part_guid_is_zero(ent)) {
        free(ent);
        return -ENOENT;
    }
    memset(ent, 0, info.gpt_entry_size);
    err = gpt_write_entry_both(disk, &info, slot, ent);
    free(ent);
    if (err)
        return err;
    err = gpt_update_crcs(disk, &info);
    if (err)
        return err;
    if (disk_flush(disk) != 0)
        return -EIO;
    return 0;
}

static int gpt_modify_entry(disk_t *disk, int slot, int what,
                            const char *label, uint64_t attrs)
{
    struct part_table_info info;
    int err = gpt_load_info(disk, &info);
    if (err)
        return err;
    if (slot < 1 || (uint32_t)slot > info.gpt_num_entries)
        return -EINVAL;
    uint8_t *ent = malloc(info.gpt_entry_size);
    if (!ent)
        return -ENOMEM;
    err = gpt_read_entry(disk, &info, slot, ent);
    if (err) {
        free(ent);
        return err;
    }
    if (part_guid_is_zero(ent)) {
        free(ent);
        return -ENOENT;
    }
    if (what == 0) {
        memset(ent + 56, 0, info.gpt_entry_size - 56);
        label_to_utf16(label, ent + 56, info.gpt_entry_size - 56);
    } else {
        wr64(ent + 48, attrs);
    }
    err = gpt_write_entry_both(disk, &info, slot, ent);
    free(ent);
    if (err)
        return err;
    err = gpt_update_crcs(disk, &info);
    if (err)
        return err;
    if (disk_flush(disk) != 0)
        return -EIO;
    return 0;
}

int part_gpt_set_label(disk_t *disk, int slot, const char *label)
{
    if (!disk || !label)
        return -EINVAL;
    if (disk->read_only)
        return -EROFS;
    return gpt_modify_entry(disk, slot, 0, label, 0);
}

int part_gpt_set_attrs(disk_t *disk, int slot, uint64_t attrs)
{
    if (!disk)
        return -EINVAL;
    if (disk->read_only)
        return -EROFS;
    return gpt_modify_entry(disk, slot, 1, NULL, attrs);
}
