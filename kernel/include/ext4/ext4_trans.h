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


#ifndef EXT4_TRANS_H
#define EXT4_TRANS_H

#ifdef __cplusplus
extern "C" {
#endif

#include <ext4_config.h>
#include <ext4_types.h>


 \
\

int ext4_trans_set_block_dirty(struct ext4_buf *buf);

 \
\
\
\
\
\

int ext4_trans_block_get_noread(struct ext4_blockdev *bdev,
			  struct ext4_block *b,
			  uint64_t lba);

 \
\
\
\
\
\

int ext4_trans_block_get(struct ext4_blockdev *bdev,
		   struct ext4_block *b,
		   uint64_t lba);

 \
\
\

int ext4_trans_try_revoke_block(struct ext4_blockdev *bdev,
			       uint64_t lba);

#ifdef __cplusplus
}
#endif

#endif  

 \
\

