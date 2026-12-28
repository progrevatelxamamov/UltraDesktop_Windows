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


#ifndef EXT4_INODE_H_
#define EXT4_INODE_H_

#ifdef __cplusplus
extern "C" {
#endif

#include <ext4_config.h>
#include <ext4_types.h>

#include <stdint.h>

 \
\
\
\

uint32_t ext4_inode_get_mode(struct ext4_sblock *sb, struct ext4_inode *inode);

 \
\
\
\

void ext4_inode_set_mode(struct ext4_sblock *sb, struct ext4_inode *inode,
			 uint32_t mode);

 \
\
\

uint32_t ext4_inode_get_uid(struct ext4_inode *inode);

 \
\
\

void ext4_inode_set_uid(struct ext4_inode *inode, uint32_t uid);

 \
\
\
\

uint64_t ext4_inode_get_size(struct ext4_sblock *sb, struct ext4_inode *inode);

 \
\
\

void ext4_inode_set_size(struct ext4_inode *inode, uint64_t size);

 \
\
\

uint32_t ext4_inode_get_access_time(struct ext4_inode *inode);

 \
\
\

void ext4_inode_set_access_time(struct ext4_inode *inode, uint32_t time);

 \
\
\

uint32_t ext4_inode_get_change_inode_time(struct ext4_inode *inode);

 \
\
\

void ext4_inode_set_change_inode_time(struct ext4_inode *inode, uint32_t time);

 \
\
\

uint32_t ext4_inode_get_modif_time(struct ext4_inode *inode);

 \
\
\

void ext4_inode_set_modif_time(struct ext4_inode *inode, uint32_t time);

 \
\
\

uint32_t ext4_inode_get_crtime(struct ext4_inode *inode);

 \
\
\

void ext4_inode_set_crtime(struct ext4_inode *inode, uint32_t time);

 \
\
\

uint32_t ext4_inode_get_del_time(struct ext4_inode *inode);

 \
\
\

void ext4_inode_set_del_time(struct ext4_inode *inode, uint32_t time);

 \
\
\

uint32_t ext4_inode_get_gid(struct ext4_inode *inode);

 \
\
\

void ext4_inode_set_gid(struct ext4_inode *inode, uint32_t gid);

 \
\
\

uint16_t ext4_inode_get_links_cnt(struct ext4_inode *inode);

 \
\
\

void ext4_inode_set_links_cnt(struct ext4_inode *inode, uint16_t cnt);

 \
\
\
\

uint64_t ext4_inode_get_blocks_count(struct ext4_sblock *sb,
				     struct ext4_inode *inode);

 \
\
\
\
\

int ext4_inode_set_blocks_count(struct ext4_sblock *sb,
				struct ext4_inode *inode, uint64_t cnt);

 \
\
\

uint32_t ext4_inode_get_flags(struct ext4_inode *inode);

 \
\
\

void ext4_inode_set_flags(struct ext4_inode *inode, uint32_t flags);

 \
\
\

uint32_t ext4_inode_get_generation(struct ext4_inode *inode);

 \
\
\

void ext4_inode_set_generation(struct ext4_inode *inode, uint32_t gen);

 \
\
\
\

uint16_t ext4_inode_get_extra_isize(struct ext4_sblock *sb,
				    struct ext4_inode *inode);

uint32_t ext4_inode_inline_capacity(struct ext4_sblock *sb,
				    struct ext4_inode *inode);
int ext4_inode_inline_read(struct ext4_sblock *sb,
			   struct ext4_inode *inode, void *buf,
			   uint32_t pos, uint32_t len, uint32_t *done);
int ext4_inode_inline_write(struct ext4_sblock *sb,
			    struct ext4_inode *inode, const void *buf,
			    uint32_t pos, uint32_t len, uint32_t *done);
int ext4_inode_inline_truncate(struct ext4_sblock *sb,
			       struct ext4_inode *inode, uint64_t size);

 \
\
\
\

void ext4_inode_set_extra_isize(struct ext4_sblock *sb,
				struct ext4_inode *inode,
				uint16_t size);

 \
\
\
\

uint64_t ext4_inode_get_file_acl(struct ext4_inode *inode,
				 struct ext4_sblock *sb);

 \
\
\
\

void ext4_inode_set_file_acl(struct ext4_inode *inode, struct ext4_sblock *sb,
			     uint64_t acl);

 \
\
\
\

uint32_t ext4_inode_get_direct_block(struct ext4_inode *inode, uint32_t idx);

 \
\
\
\

void ext4_inode_set_direct_block(struct ext4_inode *inode, uint32_t idx,
				 uint32_t block);

 \
\
\
\

uint32_t ext4_inode_get_indirect_block(struct ext4_inode *inode, uint32_t idx);

 \
\
\
\

void ext4_inode_set_indirect_block(struct ext4_inode *inode, uint32_t idx,
				   uint32_t block);

 \
\
\

uint32_t ext4_inode_get_dev(struct ext4_inode *inode);

 \
\
\

void ext4_inode_set_dev(struct ext4_inode *inode, uint32_t dev);

 \
\
\
\

uint32_t ext4_inode_type(struct ext4_sblock *sb, struct ext4_inode *inode);

 \
\
\
\
\

bool ext4_inode_is_type(struct ext4_sblock *sb, struct ext4_inode *inode,
			uint32_t type);

 \
\
\
\

bool ext4_inode_has_flag(struct ext4_inode *inode, uint32_t f);

 \
\
\

void ext4_inode_clear_flag(struct ext4_inode *inode, uint32_t f);

 \
\
\

void ext4_inode_set_flag(struct ext4_inode *inode, uint32_t f);

 \
\
\

uint32_t
ext4_inode_get_csum(struct ext4_sblock *sb, struct ext4_inode *inode);

 \
\
\

void
ext4_inode_set_csum(struct ext4_sblock *sb, struct ext4_inode *inode,
			uint32_t checksum);

 \
\
\
\

bool ext4_inode_can_truncate(struct ext4_sblock *sb, struct ext4_inode *inode);

 \
\
\
\

bool ext4_inode_is_fast_symlink(struct ext4_sblock *sb,
				struct ext4_inode *inode);

 \
\
\

struct ext4_extent_header *
ext4_inode_get_extent_header(struct ext4_inode *inode);

#ifdef __cplusplus
}
#endif

#endif  

 \
\

