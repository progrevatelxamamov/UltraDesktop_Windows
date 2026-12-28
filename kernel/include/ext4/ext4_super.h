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


#ifndef EXT4_SUPER_H_
#define EXT4_SUPER_H_

#ifdef __cplusplus
extern "C" {
#endif

#include <ext4_config.h>
#include <ext4_types.h>
#include <ext4_misc.h>

 \
\

static inline uint64_t ext4_sb_get_blocks_cnt(struct ext4_sblock *s)
{
	return ((uint64_t)to_le32(s->blocks_count_hi) << 32) |
	       to_le32(s->blocks_count_lo);
}

 \
\

static inline void ext4_sb_set_blocks_cnt(struct ext4_sblock *s, uint64_t cnt)
{
	s->blocks_count_lo = to_le32((cnt << 32) >> 32);
	s->blocks_count_hi = to_le32(cnt >> 32);
}

 \
\

static inline uint64_t ext4_sb_get_free_blocks_cnt(struct ext4_sblock *s)
{
	return ((uint64_t)to_le32(s->free_blocks_count_hi) << 32) |
	       to_le32(s->free_blocks_count_lo);
}

 \
\

static inline void ext4_sb_set_free_blocks_cnt(struct ext4_sblock *s,
					       uint64_t cnt)
{
	s->free_blocks_count_lo = to_le32((cnt << 32) >> 32);
	s->free_blocks_count_hi = to_le32(cnt >> 32);
}

 \
\

static inline uint32_t ext4_sb_get_block_size(struct ext4_sblock *s)
{
	return 1024 << to_le32(s->log_block_size);
}

 \
\

static inline uint16_t ext4_sb_get_desc_size(struct ext4_sblock *s)
{
	uint16_t size = to_le16(s->desc_size);

	return size < EXT4_MIN_BLOCK_GROUP_DESCRIPTOR_SIZE
		   ? EXT4_MIN_BLOCK_GROUP_DESCRIPTOR_SIZE
		   : size;
}

 

 \
\
\

static inline bool ext4_sb_check_flag(struct ext4_sblock *s, uint32_t v)
{
	return to_le32(s->flags) & v;
}

 \
\
\

static inline bool ext4_sb_feature_com(struct ext4_sblock *s, uint32_t v)
{
	return to_le32(s->features_compatible) & v;
}

uint32_t ext4_sb_csum_seed(struct ext4_sblock *s);

 \
\
\

static inline bool ext4_sb_feature_incom(struct ext4_sblock *s, uint32_t v)
{
	return to_le32(s->features_incompatible) & v;
}

 \
\
\

static inline bool ext4_sb_feature_ro_com(struct ext4_sblock *s, uint32_t v)
{
	return to_le32(s->features_read_only) & v;
}

 \
\
\

static inline uint32_t ext4_sb_bg_to_flex(struct ext4_sblock *s,
					  uint32_t block_group)
{
	return block_group >> to_le32(s->log_groups_per_flex);
}

 \
\

static inline uint32_t ext4_sb_flex_bg_size(struct ext4_sblock *s)
{
	return 1 << to_le32(s->log_groups_per_flex);
}

 \
\

static inline uint32_t ext4_sb_first_meta_bg(struct ext4_sblock *s)
{
	return to_le32(s->first_meta_bg);
}

 

 \
\

uint32_t ext4_block_group_cnt(struct ext4_sblock *s);

 \
\
\
\

uint32_t ext4_blocks_in_group_cnt(struct ext4_sblock *s, uint32_t bgid);

 \
\
\
\

uint32_t ext4_inodes_in_group_cnt(struct ext4_sblock *s, uint32_t bgid);

 

 \
\
\

int ext4_sb_write(struct ext4_blockdev *bdev, struct ext4_sblock *s);

 \
\
\

int ext4_sb_read(struct ext4_blockdev *bdev, struct ext4_sblock *s);

 \
\

bool ext4_sb_check(struct ext4_sblock *s);

 \
\
\

bool ext4_sb_is_super_in_bg(struct ext4_sblock *s, uint32_t block_group);

 
bool ext4_sb_sparse(uint32_t group);

 
uint32_t ext4_bg_num_gdb(struct ext4_sblock *s, uint32_t group);

 
uint32_t ext4_num_base_meta_clusters(struct ext4_sblock *s,
				     uint32_t block_group);

#ifdef __cplusplus
}
#endif

#endif  

 \
\

