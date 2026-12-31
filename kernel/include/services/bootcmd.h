#ifndef BOOTCMD_H
#define BOOTCMD_H

#include <stdint.h>
#include <stdbool.h>
#include <services/partservice.h>
#include <services/diskservice.h>

#define BOOTCMD_NAME_MAX 32

struct boot_root_info {
    bool has_disk_guid;
    bool has_part_guid;
    uint8_t disk_guid[PART_GUID_SIZE];
    uint8_t part_guid[PART_GUID_SIZE];
    char disk_name_spec[BOOTCMD_NAME_MAX];
    char part_name_spec[BOOTCMD_NAME_MAX];
    int part_index_spec;
    disk_t *disk;
    int part_index;
    char disk_name[BOOTCMD_NAME_MAX];
    char part_name[BOOTCMD_NAME_MAX];
    bool resolved;
    bool mounted;
};

void bootcmd_parse(const char *cmdline);
void bootcmd_resolve(void);
const struct boot_root_info *bootcmd_root(void);
bool bootcmd_is_root_disk(disk_t *disk);
bool bootcmd_is_root_partition(disk_t *disk, struct part_entry *e);
void bootcmd_set_root_mounted(bool mounted);
bool bootcmd_root_mounted(void);
const char *bootcmd_cmdline(void);
/* Limine-модуль по суффиксу пути/string, данные уже в ОЗУ */
const void *boot_module_find(const char *suffix, uint64_t *size_out);
/* Указатель ровно на базу limine-модуля? (освобождать нельзя - не наша память) */
bool boot_is_module_base(const void *p);

#endif
