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


#ifndef EXT4_BLOCKDEV_H_
#define EXT4_BLOCKDEV_H_

#ifdef __cplusplus
extern "C" {
#endif

#include <ext4_config.h>
#include <ext4_bcache.h>

#include <stdbool.h>
#include <stdint.h>

struct ext4_blockdev_iface {
	 \

	int (*open)(struct ext4_blockdev *bdev);

	 \
\
\
\

	int (*bread)(struct ext4_blockdev *bdev, void *buf, uint64_t blk_id,
		     uint32_t blk_cnt);

	 \
\
\

	int (*bwrite)(struct ext4_blockdev *bdev, const void *buf,
		      uint64_t blk_id, uint32_t blk_cnt);

	 \

	int (*close)(struct ext4_blockdev *bdev);

	 \
\

	int (*lock)(struct ext4_blockdev *bdev);

	 \
\

	int (*unlock)(struct ext4_blockdev *bdev);

	 
	uint32_t ph_bsize;

	 
	uint64_t ph_bcnt;

	 
	uint8_t *ph_bbuf;

	 
	uint32_t ph_refctr;

	 
	uint32_t bread_ctr;

	 
	uint32_t bwrite_ctr;

	 
	void* p_user;
};

 
struct ext4_blockdev {
	 
	struct ext4_blockdev_iface *bdif;

	 
	uint64_t part_offset;

	 
	uint64_t part_size;

	 
	struct ext4_bcache *bc;

	 
	uint32_t lg_bsize;

	 
	uint64_t lg_bcnt;

	 
	uint32_t cache_write_back;

	 
	struct ext4_fs *fs;

	void *journal;
};

 
#define EXT4_BLOCKDEV_STATIC_INSTANCE(__name, __bsize, __bcnt, __open, __bread,\
				      __bwrite, __close, __lock, __unlock)     \
	static uint8_t __name##_ph_bbuf[(__bsize)];                            \
	static struct ext4_blockdev_iface __name##_iface = {                   \
		.open = __open,                                                \
		.bread = __bread,                                              \
		.bwrite = __bwrite,                                            \
		.close = __close,                                              \
		.lock = __lock,                                                \
		.unlock = __unlock,                                            \
		.ph_bsize = __bsize,                                           \
		.ph_bcnt = __bcnt,                                             \
		.ph_bbuf = __name##_ph_bbuf,                                   \
	};								       \
	static struct ext4_blockdev __name = {                                 \
		.bdif = &__name##_iface,                                       \
		.part_offset = 0,                                              \
		.part_size =  (__bcnt) * (__bsize),                            \
	}

 \
\

int ext4_block_init(struct ext4_blockdev *bdev);

 \
\
\

int ext4_block_bind_bcache(struct ext4_blockdev *bdev, struct ext4_bcache *bc);

 \
\

int ext4_block_fini(struct ext4_blockdev *bdev);

 \
\
\

int ext4_block_flush_buf(struct ext4_blockdev *bdev, struct ext4_buf *buf);

 \
\
\
\

int ext4_block_flush_lba(struct ext4_blockdev *bdev, uint64_t lba);

 \
\
\
\

int ext4_block_set_lb_size(struct ext4_blockdev *bdev, uint32_t lb_bsize);

 \
\
\
\

int ext4_block_get_noread(struct ext4_blockdev *bdev, struct ext4_block *b,
			  uint64_t lba);

 \
\
\
\

int ext4_block_get(struct ext4_blockdev *bdev, struct ext4_block *b,
		   uint64_t lba);

 \
\
\

int ext4_block_set(struct ext4_blockdev *bdev, struct ext4_block *b);

 \
\
\
\

int ext4_blocks_get_direct(struct ext4_blockdev *bdev, void *buf, uint64_t lba,
			   uint32_t cnt);

 \
\
\
\

int ext4_blocks_set_direct(struct ext4_blockdev *bdev, const void *buf,
			   uint64_t lba, uint32_t cnt);

 \
\
\
\
\

int ext4_block_writebytes(struct ext4_blockdev *bdev, uint64_t off,
			  const void *buf, uint32_t len);

 \
\
\
\
\

int ext4_block_readbytes(struct ext4_blockdev *bdev, uint64_t off, void *buf,
			 uint32_t len);

 \
\

int ext4_block_cache_flush(struct ext4_blockdev *bdev);

 \
\
\
\
\

int ext4_block_cache_write_back(struct ext4_blockdev *bdev, uint8_t on_off);

#ifdef __cplusplus
}
#endif

#endif  

 \
\

