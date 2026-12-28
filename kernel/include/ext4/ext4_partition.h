 \
\


 \
\

 \
\
\
\
\
\
\
\
\
\
\


#ifndef EXT4_PARTITION_H_
#define EXT4_PARTITION_H_

#ifdef __cplusplus
extern "C" {
#endif

#include <ext4_config.h>
#include <ext4_blockdev.h>

#include <stdbool.h>
#include <stdint.h>

 \

#ifndef CONFIG_EXT4_PARTITIONS_COUNT
#define CONFIG_EXT4_PARTITIONS_COUNT 16
#endif

 \

#ifndef CONFIG_EXT4_MBR_EBR_MAX
#define CONFIG_EXT4_MBR_EBR_MAX 128
#endif

 \

#ifndef CONFIG_EXT4_GPT_ENTRIES_MAX_SIZE
#define CONFIG_EXT4_GPT_ENTRIES_MAX_SIZE (1024ul * 1024ul)
#endif

 \

#define EXT4_PART_NAME_SIZE (36 * 3 + 1)

 \

#define EXT4_GPT_TYPE_LINUX_FS                                                 \
	{                                                                      \
		0xaf, 0x3d, 0xc6, 0x0f, 0x83, 0x84, 0x72, 0x47,                \
		0x8e, 0x79, 0x3d, 0x69, 0xd8, 0x47, 0x7d, 0xe4                 \
	}

 
#define EXT4_MBR_TYPE_LINUX 0x83

 
enum ext4_part_table {
	EXT4_PART_TABLE_NONE = 0,
	EXT4_PART_TABLE_MBR = 1,
	EXT4_PART_TABLE_GPT = 2,
};

 \
\

#define EXT4_PART_GPT_BACKUP_USED 0x1

 
struct ext4_part_info {
	 \
\

	uint32_t number;

	 
	uint8_t mbr_type;

	 \

	uint8_t type_guid[16];

	 \

	uint8_t unique_guid[16];

	 \

	uint64_t attributes;

	 
	uint64_t first_lba;

	 
	uint64_t last_lba;

	 \

	char name[EXT4_PART_NAME_SIZE];
};

 
struct ext4_part_bdevs {
	 
	enum ext4_part_table table;

	 
	uint32_t flags;

	 
	uint32_t count;

	 \

	uint32_t total;

	 
	struct ext4_part_info info[CONFIG_EXT4_PARTITIONS_COUNT];

	 
	struct ext4_blockdev partitions[CONFIG_EXT4_PARTITIONS_COUNT];
};

 \
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\

int ext4_partition_scan(struct ext4_blockdev *parent,
			struct ext4_part_bdevs *bdevs);

 \
\

int ext4_mbr_scan_all(struct ext4_blockdev *parent,
		      struct ext4_part_bdevs *bdevs);

 \

int ext4_gpt_scan(struct ext4_blockdev *parent, struct ext4_part_bdevs *bdevs);

 \

bool ext4_part_is_linux(const struct ext4_part_info *info);

#ifdef __cplusplus
}
#endif

#endif  

 \
\

