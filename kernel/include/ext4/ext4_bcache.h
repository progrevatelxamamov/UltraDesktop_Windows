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


#ifndef EXT4_BCACHE_H_
#define EXT4_BCACHE_H_

#ifdef __cplusplus
extern "C" {
#endif

#include <ext4_config.h>

#include <stdint.h>
#include <stdbool.h>
#include <misc/tree.h>
#include <misc/queue.h>

#define EXT4_BLOCK_ZERO() 	\
	{.lb_id = 0, .data = 0}

 
struct ext4_block {
	 
	uint64_t lb_id;

	 
	struct ext4_buf *buf;

	 
	uint8_t *data;
};

struct ext4_bcache;

 
struct ext4_buf {
	 
	int flags;

	 
	uint64_t lba;

	 
	uint8_t *data;

	 
	uint32_t lru_prio;

	 
	uint32_t lru_id;

	 
	uint32_t refctr;

	 
	struct ext4_bcache *bc;

	 
	bool on_dirty_list;

	 
	RB_ENTRY(ext4_buf) lba_node;

	 
	RB_ENTRY(ext4_buf) lru_node;

	 
	SLIST_ENTRY(ext4_buf) dirty_node;

	 \
\
\
\

	void (*end_write)(struct ext4_bcache *bc,
			  struct ext4_buf *buf,
			  int res,
			  void *arg);

	 
	void *end_write_arg;
};

 
struct ext4_bcache {

	 
	uint32_t cnt;

	 
	uint32_t itemsize;

	 
	uint32_t lru_ctr;

	 
	uint32_t ref_blocks;

	 
	uint32_t max_ref_blocks;

	 
	struct ext4_blockdev *bdev;

	 
	bool dont_shake;

	 
	RB_HEAD(ext4_buf_lba, ext4_buf) lba_root;

	 
	RB_HEAD(ext4_buf_lru, ext4_buf) lru_root;

	 
	SLIST_HEAD(ext4_buf_dirty, ext4_buf) dirty_list;
};

 \
\
\
\
\
\
\
\

enum bcache_state_bits {
	BC_UPTODATE,
	BC_DIRTY,
	BC_FLUSH,
	BC_TMP
};

#define ext4_bcache_set_flag(buf, b)    \
	(buf)->flags |= 1 << (b)

#define ext4_bcache_clear_flag(buf, b)    \
	(buf)->flags &= ~(1 << (b))

#define ext4_bcache_test_flag(buf, b)    \
	(((buf)->flags & (1 << (b))) >> (b))

static inline void ext4_bcache_set_dirty(struct ext4_buf *buf) {
	ext4_bcache_set_flag(buf, BC_UPTODATE);
	ext4_bcache_set_flag(buf, BC_DIRTY);
}

static inline void ext4_bcache_clear_dirty(struct ext4_buf *buf) {
	ext4_bcache_clear_flag(buf, BC_UPTODATE);
	ext4_bcache_clear_flag(buf, BC_DIRTY);
}

 
#define ext4_bcache_inc_ref(buf) ((buf)->refctr++)

 
#define ext4_bcache_dec_ref(buf) ((buf)->refctr--)

 \
\

static inline void
ext4_bcache_insert_dirty_node(struct ext4_bcache *bc, struct ext4_buf *buf) {
	if (!buf->on_dirty_list) {
		SLIST_INSERT_HEAD(&bc->dirty_list, buf, dirty_node);
		buf->on_dirty_list = true;
	}
}

 \
\

static inline void
ext4_bcache_remove_dirty_node(struct ext4_bcache *bc, struct ext4_buf *buf) {
	if (buf->on_dirty_list) {
		SLIST_REMOVE(&bc->dirty_list, buf, ext4_buf, dirty_node);
		buf->on_dirty_list = false;
	}
}


 \
\
\
\

int ext4_bcache_init_dynamic(struct ext4_bcache *bc, uint32_t cnt,
			     uint32_t itemsize);

 \

void ext4_bcache_cleanup(struct ext4_bcache *bc);

 \
\

int ext4_bcache_fini_dynamic(struct ext4_bcache *bc);

 \
\

struct ext4_buf *ext4_buf_lowest_lru(struct ext4_bcache *bc);

 \
\

void ext4_bcache_drop_buf(struct ext4_bcache *bc, struct ext4_buf *buf);

 \
\

void ext4_bcache_invalidate_buf(struct ext4_bcache *bc,
				struct ext4_buf *buf);

 \
\
\

void ext4_bcache_invalidate_lba(struct ext4_bcache *bc,
				uint64_t from,
				uint32_t cnt);

 \
\
\
\
\
\

struct ext4_buf *
ext4_bcache_find_get(struct ext4_bcache *bc, struct ext4_block *b,
		     uint64_t lba);

 \
\
\
\
\
\

int ext4_bcache_alloc(struct ext4_bcache *bc, struct ext4_block *b,
		      bool *is_new);

 \
\
\

int ext4_bcache_free(struct ext4_bcache *bc, struct ext4_block *b);

 \
\

bool ext4_bcache_is_full(struct ext4_bcache *bc);

#ifdef __cplusplus
}
#endif

#endif  

 \
\

