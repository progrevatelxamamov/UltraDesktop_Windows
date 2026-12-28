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

#include <ext4_inode.h>
#include <ext4_super.h>
#include <string.h>

 \
\
\

static uint32_t ext4_inode_block_bits_count(uint32_t block_size)
{
	uint32_t bits = 8;
	uint32_t size = block_size;

	do {
		bits++;
		size = size >> 1;
	} while (size > 256);

	return bits;
}

uint32_t ext4_inode_get_mode(struct ext4_sblock *sb, struct ext4_inode *inode)
{
	uint32_t v = to_le16(inode->mode);

	if (ext4_get32(sb, creator_os) == EXT4_SUPERBLOCK_OS_HURD) {
		v |= ((uint32_t)to_le16(inode->osd2.hurd2.mode_high)) << 16;
	}

	return v;
}

void ext4_inode_set_mode(struct ext4_sblock *sb, struct ext4_inode *inode,
			 uint32_t mode)
{
	inode->mode = to_le16((mode << 16) >> 16);

	if (ext4_get32(sb, creator_os) == EXT4_SUPERBLOCK_OS_HURD)
		inode->osd2.hurd2.mode_high = to_le16(mode >> 16);
}

 
uint32_t ext4_inode_get_uid(struct ext4_inode *inode)
{
	return to_le16(inode->uid) |
	       ((uint32_t)to_le16(inode->osd2.linux2.uid_high) << 16);
}

void ext4_inode_set_uid(struct ext4_inode *inode, uint32_t uid)
{
	inode->uid = to_le16(uid & 0xffff);
	inode->osd2.linux2.uid_high = to_le16(uid >> 16);
}

uint64_t ext4_inode_get_size(struct ext4_sblock *sb, struct ext4_inode *inode)
{
	uint64_t v = to_le32(inode->size_lo);

	if ((ext4_get32(sb, rev_level) > 0) &&
	    (ext4_inode_is_type(sb, inode, EXT4_INODE_MODE_FILE)))
		v |= ((uint64_t)to_le32(inode->size_hi)) << 32;

	return v;
}

void ext4_inode_set_size(struct ext4_inode *inode, uint64_t size)
{
	inode->size_lo = to_le32((size << 32) >> 32);
	inode->size_hi = to_le32(size >> 32);
}

uint32_t ext4_inode_get_csum(struct ext4_sblock *sb, struct ext4_inode *inode)
{
	uint16_t inode_size = ext4_get16(sb, inode_size);
	uint32_t v = to_le16(inode->osd2.linux2.checksum_lo);

	if (inode_size > EXT4_GOOD_OLD_INODE_SIZE)
		v |= ((uint32_t)to_le16(inode->checksum_hi)) << 16;

	return v;
}

void ext4_inode_set_csum(struct ext4_sblock *sb, struct ext4_inode *inode,
			uint32_t checksum)
{
	uint16_t inode_size = ext4_get16(sb, inode_size);
	inode->osd2.linux2.checksum_lo =
		to_le16((checksum << 16) >> 16);

	if (inode_size > EXT4_GOOD_OLD_INODE_SIZE)
		inode->checksum_hi = to_le16(checksum >> 16);

}

uint32_t ext4_inode_get_access_time(struct ext4_inode *inode)
{
	return to_le32(inode->access_time);
}
void ext4_inode_set_access_time(struct ext4_inode *inode, uint32_t time)
{
	inode->access_time = to_le32(time);
}

uint32_t ext4_inode_get_change_inode_time(struct ext4_inode *inode)
{
	return to_le32(inode->change_inode_time);
}
void ext4_inode_set_change_inode_time(struct ext4_inode *inode, uint32_t time)
{
	inode->change_inode_time = to_le32(time);
}

uint32_t ext4_inode_get_modif_time(struct ext4_inode *inode)
{
	return to_le32(inode->modification_time);
}

void ext4_inode_set_modif_time(struct ext4_inode *inode, uint32_t time)
{
	inode->modification_time = to_le32(time);
}

uint32_t ext4_inode_get_crtime(struct ext4_inode *inode)
{
	return to_le32(inode->crtime);
}
void ext4_inode_set_crtime(struct ext4_inode *inode, uint32_t time)
{
	inode->crtime = to_le32(time);
}

uint32_t ext4_inode_get_del_time(struct ext4_inode *inode)
{
	return to_le32(inode->deletion_time);
}

void ext4_inode_set_del_time(struct ext4_inode *inode, uint32_t time)
{
	inode->deletion_time = to_le32(time);
}

uint32_t ext4_inode_get_gid(struct ext4_inode *inode)
{
	return to_le16(inode->gid) |
	       ((uint32_t)to_le16(inode->osd2.linux2.gid_high) << 16);
}

void ext4_inode_set_gid(struct ext4_inode *inode, uint32_t gid)
{
	inode->gid = to_le16(gid & 0xffff);
	inode->osd2.linux2.gid_high = to_le16(gid >> 16);
}

uint16_t ext4_inode_get_links_cnt(struct ext4_inode *inode)
{
	return to_le16(inode->links_count);
}
void ext4_inode_set_links_cnt(struct ext4_inode *inode, uint16_t cnt)
{
	inode->links_count = to_le16(cnt);
}

uint64_t ext4_inode_get_blocks_count(struct ext4_sblock *sb,
				     struct ext4_inode *inode)
{
	uint64_t cnt = to_le32(inode->blocks_count_lo);

	if (ext4_sb_feature_ro_com(sb, EXT4_FRO_COM_HUGE_FILE)) {

		 
		cnt |= (uint64_t)to_le16(inode->osd2.linux2.blocks_high) << 32;

		if (ext4_inode_has_flag(inode, EXT4_INODE_FLAG_HUGE_FILE)) {

			uint32_t block_count = ext4_sb_get_block_size(sb);
			uint32_t b = ext4_inode_block_bits_count(block_count);
			return cnt << (b - 9);
		}
	}

	return cnt;
}

int ext4_inode_set_blocks_count(struct ext4_sblock *sb,
				struct ext4_inode *inode, uint64_t count)
{
	 
	uint64_t max = 0;
	max = ~max >> 32;

	if (count <= max) {
		inode->blocks_count_lo = to_le32((uint32_t)count);
		inode->osd2.linux2.blocks_high = 0;
		ext4_inode_clear_flag(inode, EXT4_INODE_FLAG_HUGE_FILE);

		return EOK;
	}

	 
	if (!ext4_sb_feature_ro_com(sb, EXT4_FRO_COM_HUGE_FILE))
		return EINVAL;

	 
	max = 0;
	max = ~max >> 16;

	if (count <= max) {
		inode->blocks_count_lo = to_le32((uint32_t)count);
		inode->osd2.linux2.blocks_high = to_le16((uint16_t)(count >> 32));
		ext4_inode_clear_flag(inode, EXT4_INODE_FLAG_HUGE_FILE);
	} else {
		uint32_t block_count = ext4_sb_get_block_size(sb);
		uint32_t block_bits =ext4_inode_block_bits_count(block_count);

		ext4_inode_set_flag(inode, EXT4_INODE_FLAG_HUGE_FILE);
		count = count >> (block_bits - 9);
		inode->blocks_count_lo = to_le32((uint32_t)count);
		inode->osd2.linux2.blocks_high = to_le16((uint16_t)(count >> 32));
	}

	return EOK;
}

uint32_t ext4_inode_get_flags(struct ext4_inode *inode)
{
	return to_le32(inode->flags);
}
void ext4_inode_set_flags(struct ext4_inode *inode, uint32_t flags)
{
	inode->flags = to_le32(flags);
}

uint32_t ext4_inode_get_generation(struct ext4_inode *inode)
{
	return to_le32(inode->generation);
}
void ext4_inode_set_generation(struct ext4_inode *inode, uint32_t gen)
{
	inode->generation = to_le32(gen);
}

uint16_t ext4_inode_get_extra_isize(struct ext4_sblock *sb,
				    struct ext4_inode *inode)
{
	uint16_t inode_size = ext4_get16(sb, inode_size);
	if (inode_size > EXT4_GOOD_OLD_INODE_SIZE)
		return to_le16(inode->extra_isize);
	else
		return 0;
}

void ext4_inode_set_extra_isize(struct ext4_sblock *sb,
				struct ext4_inode *inode,
				uint16_t size)
{
	uint16_t inode_size = ext4_get16(sb, inode_size);
	if (inode_size > EXT4_GOOD_OLD_INODE_SIZE)
		inode->extra_isize = to_le16(size);
}

uint64_t ext4_inode_get_file_acl(struct ext4_inode *inode,
				 struct ext4_sblock *sb)
{
	uint64_t v = to_le32(inode->file_acl_lo);

	if (ext4_get32(sb, creator_os) == EXT4_SUPERBLOCK_OS_LINUX)
		v |= (uint64_t)to_le16(inode->osd2.linux2.file_acl_high) << 32;

	return v;
}

void ext4_inode_set_file_acl(struct ext4_inode *inode, struct ext4_sblock *sb,
			     uint64_t acl)
{
	inode->file_acl_lo = to_le32((acl << 32) >> 32);

	if (ext4_get32(sb, creator_os) == EXT4_SUPERBLOCK_OS_LINUX)
		inode->osd2.linux2.file_acl_high = to_le16((uint16_t)(acl >> 32));
}

uint32_t ext4_inode_get_direct_block(struct ext4_inode *inode, uint32_t idx)
{
	return to_le32(inode->blocks[idx]);
}
void ext4_inode_set_direct_block(struct ext4_inode *inode, uint32_t idx,
				 uint32_t block)
{
	inode->blocks[idx] = to_le32(block);
}

uint32_t ext4_inode_get_indirect_block(struct ext4_inode *inode, uint32_t idx)
{
	return to_le32(inode->blocks[idx + EXT4_INODE_INDIRECT_BLOCK]);
}

void ext4_inode_set_indirect_block(struct ext4_inode *inode, uint32_t idx,
				   uint32_t block)
{
	inode->blocks[idx + EXT4_INODE_INDIRECT_BLOCK] = to_le32(block);
}

uint32_t ext4_inode_get_dev(struct ext4_inode *inode)
{
	uint32_t dev_0, dev_1;
	dev_0 = ext4_inode_get_direct_block(inode, 0);
	dev_1 = ext4_inode_get_direct_block(inode, 1);

	if (dev_0)
		return dev_0;
	else
		return dev_1;
}

void ext4_inode_set_dev(struct ext4_inode *inode, uint32_t dev)
{
	if (dev & ~0xFFFF)
		ext4_inode_set_direct_block(inode, 1, dev);
	else
		ext4_inode_set_direct_block(inode, 0, dev);
}

uint32_t ext4_inode_type(struct ext4_sblock *sb, struct ext4_inode *inode)
{
	return (ext4_inode_get_mode(sb, inode) & EXT4_INODE_MODE_TYPE_MASK);
}

bool ext4_inode_is_type(struct ext4_sblock *sb, struct ext4_inode *inode,
			uint32_t type)
{
	return ext4_inode_type(sb, inode) == type;
}

bool ext4_inode_has_flag(struct ext4_inode *inode, uint32_t f)
{
	return ext4_inode_get_flags(inode) & f;
}

void ext4_inode_clear_flag(struct ext4_inode *inode, uint32_t f)
{
	uint32_t flags = ext4_inode_get_flags(inode);
	flags = flags & (~f);
	ext4_inode_set_flags(inode, flags);
}

void ext4_inode_set_flag(struct ext4_inode *inode, uint32_t f)
{
	uint32_t flags = ext4_inode_get_flags(inode);
	flags = flags | f;
	ext4_inode_set_flags(inode, flags);
}

bool ext4_inode_can_truncate(struct ext4_sblock *sb, struct ext4_inode *inode)
{
	if ((ext4_inode_has_flag(inode, EXT4_INODE_FLAG_APPEND)) ||
	    (ext4_inode_has_flag(inode, EXT4_INODE_FLAG_IMMUTABLE)))
		return false;

	if ((ext4_inode_is_type(sb, inode, EXT4_INODE_MODE_FILE)) ||
	    (ext4_inode_is_type(sb, inode, EXT4_INODE_MODE_DIRECTORY)) ||
	    (ext4_inode_is_type(sb, inode, EXT4_INODE_MODE_SOFTLINK)))
		return true;

	return false;
}

bool ext4_inode_is_fast_symlink(struct ext4_sblock *sb,
				struct ext4_inode *inode)
{
	uint64_t size;
	uint64_t ea_blocks = 0;

	if (!ext4_inode_is_type(sb, inode, EXT4_INODE_MODE_SOFTLINK))
		return false;

	if (ext4_inode_has_flag(inode, EXT4_INODE_FLAG_INLINE_DATA))
		return false;

	size = ext4_inode_get_size(sb, inode);
	if (size >= sizeof(inode->blocks))
		return false;

	 \
\
\
\

	if (ext4_sb_feature_incom(sb, EXT4_FINCOM_EA_INODE))
		return size != 0;

	 \
\
\

	if (ext4_inode_get_file_acl(inode, sb)) {
		uint32_t cluster_size = ext4_sb_get_block_size(sb);

		if (ext4_sb_feature_ro_com(sb, EXT4_FRO_COM_BIGALLOC))
			cluster_size = 1024 << ext4_get32(sb, log_cluster_size);

		ea_blocks = cluster_size >> 9;
	}

	return ext4_inode_get_blocks_count(sb, inode) == ea_blocks;
}

struct ext4_extent_header *
ext4_inode_get_extent_header(struct ext4_inode *inode)
{
	return (struct ext4_extent_header *)inode->blocks;
}

 \
\


#define EXT4_INLINE_DATA_MIN ((uint32_t)(sizeof(uint32_t) * EXT4_INODE_BLOCKS))
#define EXT4_INLINE_XATTR_MAGIC 0xEA020000u
#define EXT4_INLINE_XATTR_INDEX_SYSTEM 7u

#pragma pack(push, 1)
struct ext4_inline_xattr_entry {
	uint8_t e_name_len;
	uint8_t e_name_index;
	uint16_t e_value_offs;
	uint32_t e_value_block;
	uint32_t e_value_size;
	uint32_t e_hash;
	char e_name[0];
};
#pragma pack(pop)

struct ext4_inline_xattr_info {
	int found;
	uint32_t entry_off;
	uint32_t value_off;
	uint32_t value_size;
	uint32_t entries_end;
	uint32_t ifirst_off;
	uint32_t inode_size;
	uint32_t low;
};

static uint32_t ext4_inline_xattr_len(uint32_t name_len)
{
	return (sizeof(struct ext4_inline_xattr_entry) + name_len + 3u) & ~3u;
}

static int ext4_inline_xattr_scan(struct ext4_sblock *sb,
				  struct ext4_inode *inode,
				  struct ext4_inline_xattr_info *info)
{
	uint8_t *raw = (uint8_t *)inode;
	uint32_t extra;
	uint32_t hdr_off;
	uint32_t off;
	uint32_t other_end = 0;

	memset(info, 0, sizeof(*info));
	info->inode_size = ext4_get16(sb, inode_size);
	info->low = info->inode_size;
	info->entries_end = info->inode_size;
	info->ifirst_off = info->inode_size;
	if (info->inode_size <= EXT4_GOOD_OLD_INODE_SIZE)
		return EOK;
	extra = ext4_inode_get_extra_isize(sb, inode);
	hdr_off = EXT4_GOOD_OLD_INODE_SIZE + extra;
	if (hdr_off + sizeof(uint32_t) > info->inode_size)
		return EOK;
	if (*(uint32_t *)(raw + hdr_off) != to_le32(EXT4_INLINE_XATTR_MAGIC))
		return EOK;
	info->ifirst_off = hdr_off + sizeof(uint32_t);
	off = info->ifirst_off;
	while (off + sizeof(struct ext4_inline_xattr_entry) <= info->inode_size) {
		struct ext4_inline_xattr_entry *e =
		    (struct ext4_inline_xattr_entry *)(raw + off);
		uint32_t next = off + ext4_inline_xattr_len(e->e_name_len);
		if (e->e_name_len == 0)
			break;
		if (next > info->inode_size)
			break;
		if (e->e_name_index == EXT4_INLINE_XATTR_INDEX_SYSTEM &&
		    e->e_name_len == 4 && !memcmp(e->e_name, "data", 4)) {
			info->found = 1;
			info->entry_off = off;
			info->value_size = to_le32(e->e_value_size);
			info->value_off =
			    info->ifirst_off + to_le16(e->e_value_offs);
		} else {
			uint32_t vend = info->ifirst_off +
			    to_le16(e->e_value_offs) + to_le32(e->e_value_size);
			if (vend > other_end && vend <= info->inode_size)
				other_end = vend;
		}
		off = next;
	}
	info->entries_end = off;
	info->low = other_end;
	if (info->found) {
		if (info->entries_end + 4 > info->low)
			info->low = info->entries_end + 4;
	} else {
		uint32_t need = info->entries_end + ext4_inline_xattr_len(4) + 4;
		if (need > info->low)
			info->low = need;
	}
	if (info->low > info->inode_size)
		info->low = info->inode_size;
	return EOK;
}

static uint32_t ext4_inline_capacity_of(const struct ext4_inline_xattr_info *info)
{
	if (info->low >= info->inode_size)
		return EXT4_INLINE_DATA_MIN;
	return EXT4_INLINE_DATA_MIN + (info->inode_size - info->low);
}

uint32_t ext4_inode_inline_capacity(struct ext4_sblock *sb,
				    struct ext4_inode *inode)
{
	struct ext4_inline_xattr_info info;
	ext4_inline_xattr_scan(sb, inode, &info);
	return ext4_inline_capacity_of(&info);
}

static void ext4_inline_zero_range(struct ext4_inode *inode,
				   uint32_t value_off,
				   uint32_t from, uint32_t to)
{
	uint8_t *blocks = (uint8_t *)inode->blocks;
	uint8_t *raw = (uint8_t *)inode;
	if (from < EXT4_INLINE_DATA_MIN) {
		uint32_t e = to < EXT4_INLINE_DATA_MIN ? to : EXT4_INLINE_DATA_MIN;
		if (e > from)
			memset(blocks + from, 0, e - from);
	}
	if (to > EXT4_INLINE_DATA_MIN) {
		uint32_t s = from > EXT4_INLINE_DATA_MIN ?
		    from - EXT4_INLINE_DATA_MIN : 0;
		uint32_t e = to - EXT4_INLINE_DATA_MIN;
		if (e > s)
			memset(raw + value_off + s, 0, e - s);
	}
}

int ext4_inode_inline_read(struct ext4_sblock *sb, struct ext4_inode *inode,
			   void *buf, uint32_t pos, uint32_t len, uint32_t *done)
{
	struct ext4_inline_xattr_info info;
	uint8_t *raw = (uint8_t *)inode;
	uint8_t *blocks = (uint8_t *)inode->blocks;
	uint64_t size64 = ext4_inode_get_size(sb, inode);
	uint32_t size = size64 > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)size64;
	uint8_t *dst = buf;
	uint32_t total = 0;

	if (done)
		*done = 0;
	ext4_inline_xattr_scan(sb, inode, &info);
	if (pos >= size)
		return EOK;
	if (len > size - pos)
		len = size - pos;
	if (pos < EXT4_INLINE_DATA_MIN) {
		uint32_t n = len < EXT4_INLINE_DATA_MIN - pos ?
		    len : EXT4_INLINE_DATA_MIN - pos;
		memcpy(dst, blocks + pos, n);
		dst += n;
		total += n;
		len -= n;
		pos += n;
	}
	if (len) {
		uint32_t voff = pos - EXT4_INLINE_DATA_MIN;
		if (!info.found)
			return EIO;
		if (info.value_off + voff + len > info.inode_size)
			return EIO;
		memcpy(dst, raw + info.value_off + voff, len);
		total += len;
	}
	if (done)
		*done = total;
	return EOK;
}

int ext4_inode_inline_write(struct ext4_sblock *sb, struct ext4_inode *inode,
			    const void *buf, uint32_t pos, uint32_t len,
			    uint32_t *done)
{
	struct ext4_inline_xattr_info info;
	uint8_t *raw = (uint8_t *)inode;
	uint8_t *blocks = (uint8_t *)inode->blocks;
	uint64_t size64 = ext4_inode_get_size(sb, inode);
	uint32_t old_size = size64 > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)size64;
	uint32_t orig_len = len;
	uint32_t cap;
	uint32_t avail_vlen;
	uint32_t vlen;
	uint32_t need_vlen;
	uint32_t new_size;
	uint32_t wlen;
	uint32_t dst;
	struct ext4_inline_xattr_entry *e;
	const uint8_t *src = buf;

	if (done)
		*done = 0;
	if (pos > old_size)
		return EINVAL;
	ext4_inline_xattr_scan(sb, inode, &info);
	cap = ext4_inline_capacity_of(&info);
	if (pos >= cap)
		return ENOSPC;
	if (len > cap - pos)
		len = cap - pos;
	if (!len)
		return EOK;
	avail_vlen = info.inode_size - info.low;
	vlen = info.value_size;
	need_vlen = 0;
	new_size = pos + len > old_size ? pos + len : old_size;
	if (new_size > EXT4_INLINE_DATA_MIN)
		need_vlen = new_size - EXT4_INLINE_DATA_MIN;
	if (need_vlen > vlen)
		vlen = need_vlen;
	if (vlen > avail_vlen)
		vlen = avail_vlen;
	if (EXT4_INLINE_DATA_MIN + vlen < pos + len) {
		len = EXT4_INLINE_DATA_MIN + vlen - pos;
		if (!len)
			return ENOSPC;
		new_size = pos + len > old_size ? pos + len : old_size;
	}
	wlen = len;
	dst = info.inode_size - vlen;
	if (!info.found && vlen) {
		e = (struct ext4_inline_xattr_entry *)(raw + info.entries_end);
		memset(e, 0, ext4_inline_xattr_len(4));
		e->e_name_len = 4;
		e->e_name_index = EXT4_INLINE_XATTR_INDEX_SYSTEM;
		e->e_value_offs = to_le16((uint16_t)(dst - info.ifirst_off));
		e->e_value_size = to_le32(vlen);
		memcpy(e->e_name, "data", 4);
		*(uint32_t *)(raw + info.entries_end +
			      ext4_inline_xattr_len(4)) = 0;
		info.found = 1;
		info.entry_off = info.entries_end;
		info.value_off = dst;
		info.value_size = 0;
	}
	if (info.found) {
		uint32_t keep = 0;
		if (info.value_off < info.inode_size) {
			uint32_t valid = info.inode_size - info.value_off;
			if (info.value_size < valid)
				valid = info.value_size;
			keep = valid < vlen ? valid : vlen;
		}
		if (keep && dst != info.value_off)
			memmove(raw + dst, raw + info.value_off, keep);
		if (vlen > keep)
			memset(raw + dst + keep, 0, vlen - keep);
		e = (struct ext4_inline_xattr_entry *)(raw + info.entry_off);
		e->e_value_offs = to_le16((uint16_t)(dst - info.ifirst_off));
		e->e_value_size = to_le32(vlen);
		info.value_off = dst;
		info.value_size = vlen;
	}
	if (pos > old_size)
		ext4_inline_zero_range(inode, info.value_off, old_size, pos);
	if (pos < EXT4_INLINE_DATA_MIN) {
		uint32_t n = len < EXT4_INLINE_DATA_MIN - pos ?
		    len : EXT4_INLINE_DATA_MIN - pos;
		memcpy(blocks + pos, src, n);
		src += n;
		len -= n;
	}
	if (len) {
		uint32_t voff = pos + (uint32_t)(src - (const uint8_t *)buf) -
		    EXT4_INLINE_DATA_MIN;
		memcpy(raw + info.value_off + voff, src, len);
	}
	if (done)
		*done = wlen;
	return wlen < orig_len ? ENOSPC : EOK;
}

int ext4_inode_inline_truncate(struct ext4_sblock *sb,
			       struct ext4_inode *inode, uint64_t size)
{
	struct ext4_inline_xattr_info info;
	uint8_t *raw = (uint8_t *)inode;
	uint8_t *blocks = (uint8_t *)inode->blocks;
	uint64_t old64 = ext4_inode_get_size(sb, inode);
	uint32_t old_size = old64 > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)old64;
	uint32_t newsize;
	uint32_t vlen;
	uint32_t dst;
	struct ext4_inline_xattr_entry *e;

	if (size >= old64)
		return EOK;
	ext4_inline_xattr_scan(sb, inode, &info);
	if (size > ext4_inline_capacity_of(&info))
		return EINVAL;
	newsize = (uint32_t)size;
	vlen = newsize > EXT4_INLINE_DATA_MIN ?
	    newsize - EXT4_INLINE_DATA_MIN : 0;
	dst = info.inode_size - vlen;
	if (info.found) {
		uint32_t keep = 0;
		if (info.value_off < info.inode_size) {
			uint32_t valid = info.inode_size - info.value_off;
			if (info.value_size < valid)
				valid = info.value_size;
			keep = valid < vlen ? valid : vlen;
		}
		if (keep && dst != info.value_off)
			memmove(raw + dst, raw + info.value_off, keep);
		if (vlen > keep)
			memset(raw + dst + keep, 0, vlen - keep);
		e = (struct ext4_inline_xattr_entry *)(raw + info.entry_off);
		e->e_value_offs = to_le16((uint16_t)(dst - info.ifirst_off));
		e->e_value_size = to_le32(vlen);
	}
	if (newsize < EXT4_INLINE_DATA_MIN) {
		uint32_t end = old_size < EXT4_INLINE_DATA_MIN ?
		    old_size : EXT4_INLINE_DATA_MIN;
		if (end > newsize)
			memset(blocks + newsize, 0, end - newsize);
	}
	ext4_inode_set_size(inode, size);
	return EOK;
}
