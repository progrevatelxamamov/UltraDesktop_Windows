#ifndef FS_VFSDEV_H
#define FS_VFSDEV_H

#include <fs/vfs.h>
#include <services/diskservice.h>
#include <stddef.h>
#include <stdint.h>

struct vfsdev_partition {
    int index;
    uint64_t offset;
    uint64_t size;
    uint32_t type;
    char name[40];
};

int vfsdev_get_block(const char *path, disk_t **disk_out,
                     uint64_t *offset_out, uint64_t *size_out);
int vfsdev_list_partitions(disk_t *disk, struct vfsdev_partition *out, int max);
int vfsdev_partition_name(disk_t *disk, int partnum, char *buf, size_t size);
int vfsdev_ensure_dir(const char *path);

#endif
