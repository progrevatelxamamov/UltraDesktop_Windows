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


#ifndef EXT4_IALLOC_H_
#define EXT4_IALLOC_H_

#ifdef __cplusplus
extern "C" {
#endif

#include <ext4_config.h>
#include <ext4_types.h>

 \
\
\
\

void ext4_ialloc_set_bitmap_csum(struct ext4_sblock *sb, struct ext4_bgroup *bg,
				 void *bitmap);

 \
\
\
\

int ext4_ialloc_free_inode(struct ext4_fs *fs, uint32_t index, bool is_dir);

 \
\
\
\
\
\
\

int ext4_ialloc_alloc_inode(struct ext4_fs *fs, uint32_t *index, bool is_dir);

#ifdef __cplusplus
}
#endif

#endif  

 \
\

