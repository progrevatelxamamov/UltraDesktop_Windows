#ifndef PARTSERVICE_H
#define PARTSERVICE_H

#include <services/diskservice.h>
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

enum part_scheme {
    PART_SCHEME_NONE = 0,
    PART_SCHEME_MBR,
    PART_SCHEME_GPT
};

enum part_gpt_type {
    PART_GPT_TYPE_EFI_SYSTEM = 0,
    PART_GPT_TYPE_BIOS_BOOT,
    PART_GPT_TYPE_LINUX_FS,
    PART_GPT_TYPE_LINUX_SWAP,
    PART_GPT_TYPE_LINUX_LVM,
    PART_GPT_TYPE_MS_BASIC,
    PART_GPT_TYPE_MS_RESERVED,
    PART_GPT_TYPE_APPLE_HFS,
    PART_GPT_TYPE_COUNT
};

#define PART_NAME_MAX 40
#define PART_LABEL_MAX 64
#define PART_GUID_SIZE 16

#define PART_MBR_MAX_PRIMARY 4
#define PART_GPT_DEFAULT_ENTRIES 128
#define PART_GPT_DEFAULT_ENTRY_SIZE 128

struct part_entry {
    int index;
    int slot;
    bool is_logical;
    uint64_t first_lba;
    uint64_t last_lba;
    uint64_t sectors;
    uint64_t offset_bytes;
    uint64_t size_bytes;
    uint8_t mbr_type;
    bool bootable;
    uint64_t gpt_attrs;
    uint8_t type_guid[PART_GUID_SIZE];
    uint8_t unique_guid[PART_GUID_SIZE];
    char name[PART_NAME_MAX];
    char label[PART_LABEL_MAX];
};

struct part_table_info {
    disk_t *disk;
    enum part_scheme scheme;
    uint32_t sector_size;
    uint64_t total_sectors;
    int partition_count;
    bool has_mbr_signature;
    uint32_t mbr_disk_signature;
    bool has_protective_entry;
    bool gpt_header_valid;
    bool gpt_backup_valid;
    bool gpt_entries_crc_valid;
    uint64_t gpt_my_lba;
    uint64_t gpt_backup_lba;
    uint64_t gpt_first_usable;
    uint64_t gpt_last_usable;
    uint64_t gpt_entries_lba;
    uint32_t gpt_num_entries;
    uint32_t gpt_entry_size;
    uint32_t gpt_revision;
    uint32_t gpt_header_crc;
    uint32_t gpt_entries_crc;
    uint32_t gpt_stored_entries_crc;
    uint8_t gpt_disk_guid[PART_GUID_SIZE];
};

void partservice_init(void);

int part_read_table(disk_t *disk, struct part_table_info *out);
int part_scheme_of(disk_t *disk);
const char *part_scheme_name(int scheme);
void part_cache_invalidate(const char *disk_name);
int part_list(disk_t *disk, struct part_entry *out, int max);
int part_count(disk_t *disk);
int part_get_by_index(disk_t *disk, int index, struct part_entry *out);
int part_get_by_slot(disk_t *disk, int slot, struct part_entry *out);
int part_find_by_mbr_type(disk_t *disk, uint8_t type, struct part_entry *out);
int part_find_by_type_guid(disk_t *disk, const uint8_t guid[PART_GUID_SIZE],
                           struct part_entry *out);
int part_find_by_label(disk_t *disk, const char *label,
                       struct part_entry *out);

int part_format_name(disk_t *disk, int index, char *buf, size_t size);
int part_parse_dev_name(const char *name, disk_t **disk_out, int *part_out);
int part_resolve_name(const char *name, disk_t **disk_out,
                      struct part_entry *out);
int part_get_block(const char *path, disk_t **disk_out,
                   uint64_t *offset_out, uint64_t *size_out);

int part_guid_parse(const char *text, uint8_t out[PART_GUID_SIZE]);
int part_guid_format(const uint8_t guid[PART_GUID_SIZE], char *buf,
                     size_t size);
bool part_guid_equal(const uint8_t a[PART_GUID_SIZE],
                     const uint8_t b[PART_GUID_SIZE]);
bool part_guid_is_zero(const uint8_t guid[PART_GUID_SIZE]);
int part_gpt_well_known_guid(int type, uint8_t out[PART_GUID_SIZE]);
const char *part_mbr_type_name(uint8_t type);

int part_verify_gpt(disk_t *disk);

int part_write_mbr_entry(disk_t *disk, int slot, bool bootable, uint8_t type,
                         uint64_t first_lba, uint64_t sectors);
int part_clear_mbr_entry(disk_t *disk, int slot);
int part_format_mbr(disk_t *disk);
int part_format_gpt(disk_t *disk);
int part_gpt_add(disk_t *disk, uint64_t first_lba, uint64_t last_lba,
                 const uint8_t type_guid[PART_GUID_SIZE],
                 const uint8_t unique_guid[PART_GUID_SIZE],
                 const char *label, uint64_t attrs, int *slot_out);
int part_gpt_remove(disk_t *disk, int slot);
int part_gpt_set_label(disk_t *disk, int slot, const char *label);
int part_gpt_set_attrs(disk_t *disk, int slot, uint64_t attrs);

#endif
