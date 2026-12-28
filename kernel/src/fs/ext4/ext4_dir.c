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


#include <ext4_config.h>
#include <ext4_types.h>
#include <ext4_misc.h>
#include <ext4_errno.h>
#include <ext4_debug.h>

#include <ext4_trans.h>
#include <ext4_dir.h>
#include <ext4_dir_idx.h>
#include <ext4_crc32.h>
#include <ext4_inode.h>
#include <ext4_fs.h>

#include <string.h>
#include <stdlib.h>

 

 
static struct ext4_dir_entry_tail *
ext4_dir_get_tail(struct ext4_inode_ref *inode_ref,
		struct ext4_dir_en *de)
{
	struct ext4_dir_entry_tail *t;
	struct ext4_sblock *sb = &inode_ref->fs->sb;

	t = EXT4_DIRENT_TAIL(de, ext4_sb_get_block_size(sb));

	if (t->reserved_zero1 || t->reserved_zero2)
		return NULL;
	if (to_le16(t->rec_len) != sizeof(struct ext4_dir_entry_tail))
		return NULL;
	if (t->reserved_ft != EXT4_DIRENTRY_DIR_CSUM)
		return NULL;

	return t;
}

#if CONFIG_META_CSUM_ENABLE
static uint32_t ext4_dir_csum(struct ext4_inode_ref *inode_ref,
			      struct ext4_dir_en *dirent, int size)
{
	uint32_t csum;
	struct ext4_sblock *sb = &inode_ref->fs->sb;
	uint32_t ino_index = to_le32(inode_ref->index);
	uint32_t ino_gen = to_le32(ext4_inode_get_generation(inode_ref->inode));

	 
	csum = ext4_sb_csum_seed(sb);
	 \

	csum = ext4_crc32c(csum, &ino_index, sizeof(ino_index));
	csum = ext4_crc32c(csum, &ino_gen, sizeof(ino_gen));
	 
	csum = ext4_crc32c(csum, dirent, size);
	return csum;
}
#else
#define ext4_dir_csum(...) 0
#endif

bool ext4_dir_csum_verify(struct ext4_inode_ref *inode_ref,
			      struct ext4_dir_en *dirent)
{
#ifdef CONFIG_META_CSUM_ENABLE
	struct ext4_dir_entry_tail *t;
	struct ext4_sblock *sb = &inode_ref->fs->sb;

	 
	if (ext4_sb_feature_ro_com(sb, EXT4_FRO_COM_METADATA_CSUM)) {
		t = ext4_dir_get_tail(inode_ref, dirent);
		if (!t) {
			 
			return false;
		}

		ptrdiff_t __unused diff = (char *)t - (char *)dirent;
		uint32_t csum = ext4_dir_csum(inode_ref, dirent, diff);
		if (t->checksum != to_le32(csum))
			return false;

	}
#endif
	return true;
}

void ext4_dir_init_entry_tail(struct ext4_dir_entry_tail *t)
{
	memset(t, 0, sizeof(struct ext4_dir_entry_tail));
	t->rec_len = to_le16(sizeof(struct ext4_dir_entry_tail));
	t->reserved_ft = EXT4_DIRENTRY_DIR_CSUM;
}

void ext4_dir_set_csum(struct ext4_inode_ref *inode_ref,
			   struct ext4_dir_en *dirent)
{
	struct ext4_dir_entry_tail *t;
	struct ext4_sblock *sb = &inode_ref->fs->sb;

	 
	if (ext4_sb_feature_ro_com(sb, EXT4_FRO_COM_METADATA_CSUM)) {
		t = ext4_dir_get_tail(inode_ref, dirent);
		if (!t) {
			 
			return;
		}

		ptrdiff_t __unused diff = (char *)t - (char *)dirent;
		uint32_t csum = ext4_dir_csum(inode_ref, dirent, diff);
		t->checksum = to_le32(csum);
	}
}

 \
\
\
\
\
\
\
\

static bool ext4_dir_en_is_valid(struct ext4_sblock *sb, uint32_t block_size,
				 uint32_t off_in_block, struct ext4_dir_en *en)
{
	const uint32_t min_len = sizeof(struct ext4_fake_dir_entry) + 4;

	 
	if ((off_in_block % 4) != 0 || off_in_block + min_len > block_size)
		return false;

	uint32_t rec_len = ext4_dir_en_get_entry_len(en);
	uint32_t name_len = ext4_dir_en_get_name_len(sb, en);

	 
	if ((rec_len % 4) != 0 || rec_len < min_len ||
	    rec_len > block_size - off_in_block)
		return false;

	 
	if (name_len > EXT4_DIRECTORY_FILENAME_LEN ||
	    sizeof(struct ext4_fake_dir_entry) + name_len > rec_len)
		return false;

	if (ext4_dir_en_get_inode(en) > ext4_get32(sb, inodes_count))
		return false;

	return true;
}

 \
\
\
\
\

static int ext4_dir_get_dblk(struct ext4_inode_ref *inode_ref,
			     ext4_lblk_t iblock, ext4_fsblk_t *fblock)
{
	 
	return ext4_fs_get_inode_dblk_idx(inode_ref, iblock, fblock, true);
}

 \
\
\
\

static int ext4_dir_iterator_set(struct ext4_dir_iter *it,
				 uint32_t block_size)
{
	uint32_t off_in_block = it->curr_off % block_size;
	struct ext4_sblock *sb = &it->inode_ref->fs->sb;
	struct ext4_dir_en *en;

	it->curr = NULL;

	en = (void *)(it->curr_blk.data + off_in_block);
	if (!ext4_dir_en_is_valid(sb, block_size, off_in_block, en))
		return EIO;

	 
	it->curr = en;
	return EOK;
}

 \
\
\
\
\
\

static int ext4_dir_inline_virtual(struct ext4_sblock *sb, uint32_t self_ino,
				   const uint8_t *raw, uint32_t raw_size,
				   uint8_t **out, uint32_t *out_size)
{
	uint8_t *buf;
	struct ext4_dir_en *en;
	uint32_t parent_ino;

	*out = 0;
	*out_size = 0;
	if (raw_size < sizeof(uint32_t))
		return EOK;
	buf = malloc((size_t)raw_size + 20);
	if (!buf)
		return ENOMEM;
	memset(buf, 0, (size_t)raw_size + 20);
	parent_ino = to_le32(*(const uint32_t *)raw);
	en = (struct ext4_dir_en *)buf;
	ext4_dir_en_set_inode(en, self_ino);
	ext4_dir_en_set_entry_len(en, 12);
	ext4_dir_en_set_name_len(sb, en, 1);
	ext4_dir_en_set_inode_type(sb, en, EXT4_DE_DIR);
	en->name[0] = '.';
	en = (struct ext4_dir_en *)(buf + 12);
	ext4_dir_en_set_inode(en, parent_ino);
	ext4_dir_en_set_entry_len(en, 12);
	ext4_dir_en_set_name_len(sb, en, 2);
	ext4_dir_en_set_inode_type(sb, en, EXT4_DE_DIR);
	en->name[0] = '.';
	en->name[1] = '.';
	memcpy(buf + 24, raw + sizeof(uint32_t), raw_size - sizeof(uint32_t));
	*out = buf;
	*out_size = raw_size + 20;
	return EOK;
}

static int ext4_dir_iterator_seek(struct ext4_dir_iter *it, uint64_t pos)
{
	struct ext4_sblock *sb = &it->inode_ref->fs->sb;
	struct ext4_inode *inode = it->inode_ref->inode;
	struct ext4_blockdev *bdev = it->inode_ref->fs->bdev;
	uint64_t size = ext4_inode_get_size(sb, inode);
	uint32_t block_size = ext4_sb_get_block_size(sb);
	int r;

	 
	if (ext4_inode_has_flag(it->inode_ref->inode, EXT4_INODE_FLAG_INLINE_DATA)) {
		struct ext4_sblock *isb = &it->inode_ref->fs->sb;
		struct ext4_inode *iinode = it->inode_ref->inode;
		if (!it->inline_data) {
			uint32_t done = 0;
			uint64_t sz = ext4_inode_get_size(isb, iinode);
			uint32_t isize = sz > 0x10000 ? 0x10000 : (uint32_t)sz;
			uint8_t *rawbuf = malloc(isize ? isize : 1);
			uint8_t *vbuf = 0;
			uint32_t vsize = 0;
			if (!rawbuf)
				return ENOMEM;
			r = ext4_inode_inline_read(isb, iinode, rawbuf, 0, isize, &done);
			if (r != EOK) {
				free(rawbuf);
				return r;
			}
			r = ext4_dir_inline_virtual(isb, it->inode_ref->index, rawbuf, done, &vbuf, &vsize);
			free(rawbuf);
			if (r != EOK)
				return r;
			it->inline_data = vbuf;
			it->inline_size = vsize;
		}
		it->curr = 0;
		if (pos >= it->inline_size) {
			it->curr_off = pos;
			return EOK;
		}
		{
			struct ext4_dir_en *en = (struct ext4_dir_en *)(it->inline_data + pos);
			uint16_t rl = ext4_dir_en_get_entry_len(en);
			if (rl < 8 || pos + rl > it->inline_size) {
				it->curr_off = pos;
				return EOK;
			}
			it->curr = en;
			it->curr_off = pos;
			return EOK;
		}
	}

	it->curr = NULL;

	while (pos < size) {
		 
		uint64_t current_blk_idx = it->curr_off / block_size;
		uint32_t next_blk_idx = (uint32_t)(pos / block_size);

		 \
\

		if (it->curr_blk.lb_id && current_blk_idx == next_blk_idx) {
			it->curr_off = pos;
			return ext4_dir_iterator_set(it, block_size);
		}

		 
		if (it->curr_blk.lb_id) {
			r = ext4_block_set(bdev, &it->curr_blk);
			it->curr_blk.lb_id = 0;

			if (r != EOK)
				return r;
		}

		ext4_fsblk_t next_blk;
		r = ext4_dir_get_dblk(it->inode_ref, next_blk_idx, &next_blk);
		if (r != EOK)
			return r;

		if (next_blk == 0) {
			 
			pos = ((uint64_t)next_blk_idx + 1) * block_size;
			continue;
		}

		r = ext4_trans_block_get(bdev, &it->curr_blk, next_blk);
		if (r != EOK) {
			it->curr_blk.lb_id = 0;
			return r;
		}

		it->curr_off = pos;
		return ext4_dir_iterator_set(it, block_size);
	}

	 
	if (it->curr_blk.lb_id) {
		r = ext4_block_set(bdev, &it->curr_blk);
		it->curr_blk.lb_id = 0;
		if (r != EOK)
			return r;
	}

	it->curr_off = pos;
	return EOK;
}

int ext4_dir_iterator_init(struct ext4_dir_iter *it,
			   struct ext4_inode_ref *inode_ref, uint64_t pos)
{
	it->inode_ref = inode_ref;
	it->curr = 0;
	it->curr_off = 0;
	it->curr_blk.lb_id = 0;
	it->inline_data = 0;
	it->inline_size = 0;

	int r = ext4_dir_iterator_seek(it, pos);
	if (r != EOK) {
		 
		ext4_dir_iterator_fini(it);
	}

	return r;
}

int ext4_dir_iterator_next(struct ext4_dir_iter *it)
{
	int r = EOK;
	uint16_t skip;

	 \

	while (r == EOK && it->curr) {
		skip = ext4_dir_en_get_entry_len(it->curr);
		r = ext4_dir_iterator_seek(it, it->curr_off + skip);

		 
		if (it->curr && ext4_dir_en_get_inode(it->curr) != 0)
			break;
	}

	return r;
}

int ext4_dir_iterator_fini(struct ext4_dir_iter *it)
{
	it->curr = 0;

	if (it->inline_data) {
		free(it->inline_data);
		it->inline_data = 0;
		it->inline_size = 0;
	}

	if (it->curr_blk.lb_id)
		return ext4_block_set(it->inode_ref->fs->bdev, &it->curr_blk);

	return EOK;
}

void ext4_dir_write_entry(struct ext4_sblock *sb, struct ext4_dir_en *en,
			  uint16_t entry_len, struct ext4_inode_ref *child,
			  const char *name, size_t name_len)
{
	 
	ext4_assert(entry_len <= ext4_sb_get_block_size(sb));

	 
	switch (ext4_inode_type(sb, child->inode)) {
	case EXT4_INODE_MODE_DIRECTORY:
		ext4_dir_en_set_inode_type(sb, en, EXT4_DE_DIR);
		break;
	case EXT4_INODE_MODE_FILE:
		ext4_dir_en_set_inode_type(sb, en, EXT4_DE_REG_FILE);
		break;
	case EXT4_INODE_MODE_SOFTLINK:
		ext4_dir_en_set_inode_type(sb, en, EXT4_DE_SYMLINK);
		break;
	case EXT4_INODE_MODE_CHARDEV:
		ext4_dir_en_set_inode_type(sb, en, EXT4_DE_CHRDEV);
		break;
	case EXT4_INODE_MODE_BLOCKDEV:
		ext4_dir_en_set_inode_type(sb, en, EXT4_DE_BLKDEV);
		break;
	case EXT4_INODE_MODE_FIFO:
		ext4_dir_en_set_inode_type(sb, en, EXT4_DE_FIFO);
		break;
	case EXT4_INODE_MODE_SOCKET:
		ext4_dir_en_set_inode_type(sb, en, EXT4_DE_SOCK);
		break;
	default:
		 
		ext4_dir_en_set_inode_type(sb, en, EXT4_DE_UNKNOWN);
	}

	 
	ext4_dir_en_set_inode(en, child->index);
	ext4_dir_en_set_entry_len(en, entry_len);
	ext4_dir_en_set_name_len(sb, en, (uint16_t)name_len);

	 
	memcpy(en->name, name, name_len);
}

int ext4_dir_add_entry(struct ext4_inode_ref *parent, const char *name,
		       uint32_t name_len, struct ext4_inode_ref *child)
{
	int r;
	struct ext4_fs *fs = parent->fs;
	struct ext4_sblock *sb = &parent->fs->sb;

	if (ext4_inode_has_flag(parent->inode, EXT4_INODE_FLAG_INLINE_DATA))
		return ENOTSUP;

#if CONFIG_DIR_INDEX_ENABLE
	 
	if ((ext4_sb_feature_com(sb, EXT4_FCOM_DIR_INDEX)) &&
	    (ext4_inode_has_flag(parent->inode, EXT4_INODE_FLAG_INDEX))) {
		r = ext4_dir_dx_add_entry(parent, child, name, name_len);

		 
		if (r != EXT4_ERR_BAD_DX_DIR) {
			if (r != EOK)
				return r;

			return EOK;
		}

		 
		ext4_inode_clear_flag(parent->inode, EXT4_INODE_FLAG_INDEX);
		parent->dirty = true;
	}
#endif

	 
	uint32_t iblock = 0;
	ext4_fsblk_t fblock = 0;
	uint32_t block_size = ext4_sb_get_block_size(sb);
	uint64_t inode_size = ext4_inode_get_size(sb, parent->inode);
	uint32_t total_blocks = (uint32_t)(inode_size / block_size);

	 
	for (iblock = 0; iblock < total_blocks; ++iblock) {
		r = ext4_dir_get_dblk(parent, iblock, &fblock);
		if (r != EOK)
			return r;

		 
		if (fblock == 0)
			continue;

		struct ext4_block block;
		r = ext4_trans_block_get(fs->bdev, &block, fblock);
		if (r != EOK)
			return r;

		if (!ext4_dir_csum_verify(parent, (void *)block.data)) {
			ext4_dbg(DEBUG_DIR,
				 DBG_WARN "Leaf block checksum failed."
				 "Inode: %" PRIu32", "
				 "Block: %" PRIu32"\n",
				 parent->index,
				 iblock);
		}

		 
		int ri = ext4_dir_try_insert_entry(sb, parent, &block, child,
						   name, name_len);

		r = ext4_block_set(fs->bdev, &block);
		if (r != EOK)
			return r;

		 
		if (ri != ENOSPC)
			return ri;
	}

	 

	iblock = 0;
	fblock = 0;
	r = ext4_fs_append_inode_dblk(parent, &fblock, &iblock);
	if (r != EOK)
		return r;

	 
	struct ext4_block b;

	r = ext4_trans_block_get_noread(fs->bdev, &b, fblock);
	if (r != EOK)
		return r;

	 
	memset(b.data, 0, block_size);
	struct ext4_dir_en *blk_en = (void *)b.data;

	 
	if (ext4_sb_feature_ro_com(sb, EXT4_FRO_COM_METADATA_CSUM)) {
		uint16_t el = block_size - sizeof(struct ext4_dir_entry_tail);
		ext4_dir_write_entry(sb, blk_en, el, child, name, name_len);
		ext4_dir_init_entry_tail(EXT4_DIRENT_TAIL(b.data, block_size));
	} else {
		ext4_dir_write_entry(sb, blk_en, block_size, child, name,
				name_len);
	}

	ext4_dir_set_csum(parent, (void *)b.data);
	ext4_trans_set_block_dirty(b.buf);
	r = ext4_block_set(fs->bdev, &b);

	return r;
}

int ext4_dir_find_entry(struct ext4_dir_search_result *result,
			struct ext4_inode_ref *parent, const char *name,
			uint32_t name_len)
{
	int r;
	struct ext4_sblock *sb = &parent->fs->sb;

	 
	result->block.lb_id = 0;
	result->dentry = NULL;

#if CONFIG_DIR_INDEX_ENABLE
	 \
\

	bool dots = name_len && name_len <= 2 && name[0] == '.' &&
		    (name_len == 1 || name[1] == '.');

	 
	if ((ext4_sb_feature_com(sb, EXT4_FCOM_DIR_INDEX)) &&
	    (ext4_inode_has_flag(parent->inode, EXT4_INODE_FLAG_INDEX)) &&
	    !dots) {
		r = ext4_dir_dx_find_entry(result, parent, name_len, name);
		 
		if (r != EXT4_ERR_BAD_DX_DIR) {
			if (r != EOK)
				return r;

			return EOK;
		}

		 
		ext4_inode_clear_flag(parent->inode, EXT4_INODE_FLAG_INDEX);
		parent->dirty = true;
	}
#endif

	if (ext4_inode_has_flag(parent->inode, EXT4_INODE_FLAG_INLINE_DATA)) {
		uint32_t isize = (uint32_t)ext4_inode_get_size(sb, parent->inode);
		uint32_t done = 0;
		uint32_t off = 0;
		uint8_t *buf = malloc(isize ? isize : 1);
		if (!buf)
			return ENOMEM;
		uint8_t *vbuf = 0;
		uint32_t vsize = 0;
		r = ext4_inode_inline_read(sb, parent->inode, buf, 0, isize, &done);
		if (r != EOK) {
			free(buf);
			return r;
		}
		r = ext4_dir_inline_virtual(sb, parent->index, buf, done, &vbuf, &vsize);
		free(buf);
		if (r != EOK)
			return r;
		buf = vbuf;
		done = vsize;
		result->block.data = buf;
		result->block.buf = 0;
		result->block.lb_id = (uint64_t)-1;
		while (off + 8 <= done) {
			struct ext4_dir_en *en = (struct ext4_dir_en *)(buf + off);
			uint16_t rl = ext4_dir_en_get_entry_len(en);
			uint16_t nl;
			if (rl < 8 || off + rl > done)
				break;
			nl = ext4_dir_en_get_name_len(sb, en);
			if (ext4_dir_en_get_inode(en) != 0 && nl == name_len &&
			    !memcmp(en->name, name, nl)) {
				result->dentry = en;
				return EOK;
			}
			off += rl;
		}
		return ENOENT;
	}

	 

	uint32_t iblock;
	ext4_fsblk_t fblock;
	uint32_t block_size = ext4_sb_get_block_size(sb);
	uint64_t inode_size = ext4_inode_get_size(sb, parent->inode);
	uint32_t total_blocks = (uint32_t)(inode_size / block_size);

	 
	for (iblock = 0; iblock < total_blocks; ++iblock) {
		 
		r = ext4_dir_get_dblk(parent, iblock, &fblock);
		if (r != EOK)
			return r;

		 
		if (fblock == 0)
			continue;

		 
		struct ext4_block b;
		r = ext4_trans_block_get(parent->fs->bdev, &b, fblock);
		if (r != EOK)
			return r;

		if (!ext4_dir_csum_verify(parent, (void *)b.data)) {
			ext4_dbg(DEBUG_DIR,
				 DBG_WARN "Leaf block checksum failed."
				 "Inode: %" PRIu32", "
				 "Block: %" PRIu32"\n",
				 parent->index,
				 iblock);
		}

		 
		struct ext4_dir_en *res_entry;
		r = ext4_dir_find_in_block(&b, sb, name_len, name, &res_entry);
		if (r == EOK) {
			result->block = b;
			result->dentry = res_entry;
			return EOK;
		}

		 

		int rb = ext4_block_set(parent->fs->bdev, &b);
		if (rb != EOK)
			return rb;

		 
		if (r != ENOENT)
			return r;
	}

	return ENOENT;
}

int ext4_dir_remove_entry(struct ext4_inode_ref *parent, const char *name,
			  uint32_t name_len)
{
	struct ext4_sblock *sb = &parent->fs->sb;
	 
	if (!ext4_inode_is_type(sb, parent->inode, EXT4_INODE_MODE_DIRECTORY))
		return ENOTDIR;

	if (ext4_inode_has_flag(parent->inode, EXT4_INODE_FLAG_INLINE_DATA))
		return ENOTSUP;

	 
	struct ext4_dir_search_result result;
	int rc = ext4_dir_find_entry(&result, parent, name, name_len);
	if (rc != EOK)
		return rc;

	 
	ext4_dir_en_set_inode(result.dentry, 0);

	 
	uint32_t pos = (uint8_t *)result.dentry - result.block.data;

	 \
\
\

	if (pos != 0) {
		uint32_t offset = 0;

		 
		struct ext4_dir_en *tmp_de =(void *)result.block.data;
		uint16_t de_len = ext4_dir_en_get_entry_len(tmp_de);

		 
		while ((offset + de_len) < pos) {
			offset += ext4_dir_en_get_entry_len(tmp_de);
			tmp_de = (void *)(result.block.data + offset);
			de_len = ext4_dir_en_get_entry_len(tmp_de);
		}

		ext4_assert(de_len + offset == pos);

		 
		uint16_t del_len;
		del_len = ext4_dir_en_get_entry_len(result.dentry);
		ext4_dir_en_set_entry_len(tmp_de, de_len + del_len);
	}

	ext4_dir_set_csum(parent,
			(struct ext4_dir_en *)result.block.data);
	ext4_trans_set_block_dirty(result.block.buf);

	return ext4_dir_destroy_result(parent, &result);
}

int ext4_dir_try_insert_entry(struct ext4_sblock *sb,
			      struct ext4_inode_ref *inode_ref,
			      struct ext4_block *dst_blk,
			      struct ext4_inode_ref *child, const char *name,
			      uint32_t name_len)
{
	 
	uint32_t block_size = ext4_sb_get_block_size(sb);
	uint16_t required_len = sizeof(struct ext4_fake_dir_entry) + name_len;

	if ((required_len % 4) != 0)
		required_len += 4 - (required_len % 4);

	uint32_t off = 0;

	 \
\
\

	while (off < block_size) {
		struct ext4_dir_en *start = (void *)(dst_blk->data + off);

		 
		if (!ext4_dir_en_is_valid(sb, block_size, off, start))
			return EIO;

		uint32_t inode = ext4_dir_en_get_inode(start);
		uint16_t rec_len = ext4_dir_en_get_entry_len(start);
		uint8_t itype = ext4_dir_en_get_inode_type(sb, start);

		 
		if ((inode == 0) && (itype != EXT4_DIRENTRY_DIR_CSUM) &&
		    (rec_len >= required_len)) {
			ext4_dir_write_entry(sb, start, rec_len, child, name,
					     name_len);
			ext4_dir_set_csum(inode_ref, (void *)dst_blk->data);
			ext4_trans_set_block_dirty(dst_blk->buf);

			return EOK;
		}

		 
		if (inode != 0) {
			uint16_t used_len;
			used_len = ext4_dir_en_get_name_len(sb, start);

			uint16_t sz;
			sz = sizeof(struct ext4_fake_dir_entry) + used_len;

			if ((used_len % 4) != 0)
				sz += 4 - (used_len % 4);

			uint16_t free_space = rec_len - sz;

			 
			if (free_space >= required_len) {
				 
				struct ext4_dir_en * new_entry;
				new_entry = (void *)((uint8_t *)start + sz);
				ext4_dir_en_set_entry_len(start, sz);
				ext4_dir_write_entry(sb, new_entry, free_space,
						     child, name, name_len);

				ext4_dir_set_csum(inode_ref,
						  (void *)dst_blk->data);
				ext4_trans_set_block_dirty(dst_blk->buf);
				return EOK;
			}
		}

		 
		off += rec_len;
	}

	 
	return ENOSPC;
}

int ext4_dir_find_in_block(struct ext4_block *block, struct ext4_sblock *sb,
			   size_t name_len, const char *name,
			   struct ext4_dir_en **res_entry)
{
	uint32_t block_size = ext4_sb_get_block_size(sb);
	uint32_t off = 0;

	 
	while (off < block_size) {
		struct ext4_dir_en *de = (void *)(block->data + off);

		 
		if (!ext4_dir_en_is_valid(sb, block_size, off, de))
			return EIO;

		 
		if (ext4_dir_en_get_inode(de) != 0) {
			 
			uint16_t el = ext4_dir_en_get_name_len(sb, de);
			if (el == name_len) {
				 
				if (memcmp(name, de->name, name_len) == 0) {
					*res_entry = de;
					return EOK;
				}
			}
		}

		 
		off += ext4_dir_en_get_entry_len(de);
	}

	 
	return ENOENT;
}

int ext4_dir_destroy_result(struct ext4_inode_ref *parent,
			    struct ext4_dir_search_result *result)
{
	if (result->block.lb_id == (uint64_t)-1) {
		free(result->block.data);
		result->block.data = 0;
		result->block.lb_id = 0;
		return EOK;
	}
	if (result->block.lb_id)
		return ext4_block_set(parent->fs->bdev, &result->block);

	return EOK;
}

 \
\

