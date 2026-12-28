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


#ifndef EXT4_H_
#define EXT4_H_

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stddef.h>

#include <ext4_config.h>
#include <ext4_types.h>
#include <ext4_errno.h>
#include <ext4_oflags.h>
#include <ext4_debug.h>

#include <ext4_blockdev.h>

 

 
struct ext4_lock {

	 
	void (*lock)(void);

	 
	void (*unlock)(void);
};

 

 
typedef struct ext4_file {

	 
	struct ext4_mountpoint *mp;

	 
	uint32_t inode;

	 
	uint32_t flags;

	 
	uint64_t fsize;

	 
	uint64_t fpos;
} ext4_file;

 

 
typedef struct ext4_direntry {
	uint32_t inode;
	uint16_t entry_length;
	uint8_t name_length;
	uint8_t inode_type;
	uint8_t name[255];
} ext4_direntry;

 
typedef struct ext4_dir {
	 
	ext4_file f;
	 
	ext4_direntry de;
	 
	uint64_t next_off;
} ext4_dir;

 

 \
\
\
\
\

int ext4_device_register(struct ext4_blockdev *bd,
			 const char *dev_name);

 \
\
\
\

int ext4_device_unregister(const char *dev_name);

 \
\

int ext4_device_unregister_all(void);

 \
\
\
\
\
\
\
\
\

int ext4_mount(const char *dev_name,
	       const char *mount_point,
	       bool read_only);

 \
\
\
\

int ext4_umount(const char *mount_point);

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

int ext4_journal_start(const char *mount_point);

 \
\
\
\
\

int ext4_journal_stop(const char *mount_point);

 \
\
\
\
\

int ext4_recover(const char *mount_point);

 
struct ext4_mount_stats {
	uint32_t inodes_count;
	uint32_t free_inodes_count;
	uint64_t blocks_count;
	uint64_t free_blocks_count;

	uint32_t block_size;
	uint32_t block_group_count;
	uint32_t blocks_per_group;
	uint32_t inodes_per_group;

	char volume_name[16];
};

 \
\
\
\
\

int ext4_mount_point_stats(const char *mount_point,
			   struct ext4_mount_stats *stats);

 \
\
\
\
\

int ext4_mount_setup_locks(const char *mount_point,
			   const struct ext4_lock *locks);

 \
\
\
\
\

int ext4_get_sblock(const char *mount_point, struct ext4_sblock **sb);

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
\

int ext4_cache_write_back(const char *path, bool on);


 \
\
\
\

int ext4_cache_flush(const char *path);

 

 \
\
\
\

int ext4_fremove(const char *path);

 \
\
\
\
\

int ext4_flink(const char *path, const char *hardlink_path);

 \
\
\

int ext4_frename(const char *path, const char *new_path);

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

int ext4_fopen(ext4_file *file, const char *path, const char *flags);

 \
\
\
\
\
\

int ext4_fopen2(ext4_file *file, const char *path, int flags);

 \
\
\
\

int ext4_fclose(ext4_file *file);


 \
\
\
\
\

int ext4_ftruncate(ext4_file *file, uint64_t size);

 \
\
\
\
\
\
\

int ext4_fread(ext4_file *file, void *buf, size_t size, size_t *rcnt);

 \
\
\
\
\
\
\

int ext4_fwrite(ext4_file *file, const void *buf, size_t size, size_t *wcnt);

 \
\
\
\
\
\
\
\
\

int ext4_fseek(ext4_file *file, int64_t offset, uint32_t origin);

 \
\
\
\

uint64_t ext4_ftell(ext4_file *file);

 \
\
\
\

uint64_t ext4_fsize(ext4_file *file);


 \
\
\
\
\
\

int ext4_raw_inode_fill(const char *path, uint32_t *ret_ino,
			struct ext4_inode *inode);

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

int ext4_inode_exist(const char *path, int type);

 \
\
\
\
\

int ext4_mode_set(const char *path, uint32_t mode);


 \
\
\
\
\

int ext4_mode_get(const char *path, uint32_t *mode);

 \
\
\
\
\
\

int ext4_owner_set(const char *path, uint32_t uid, uint32_t gid);

 \
\
\
\
\
\

int ext4_owner_get(const char *path, uint32_t *uid, uint32_t *gid);

 \
\
\
\
\

int ext4_atime_set(const char *path, uint32_t atime);

 \
\
\
\
\

int ext4_mtime_set(const char *path, uint32_t mtime);

 \
\
\
\
\

int ext4_ctime_set(const char *path, uint32_t ctime);

 \
\
\
\
\

int ext4_atime_get(const char *path, uint32_t *atime);

 \
\
\
\
\

int ext4_mtime_get(const char *path, uint32_t *mtime);

 \
\
\
\
\

int ext4_ctime_get(const char *path, uint32_t *ctime);

 \
\
\
\
\

int ext4_crtime_set(const char *path, uint32_t crtime);

 \
\
\
\
\

int ext4_crtime_get(const char *path, uint32_t *crtime);

 \
\
\
\
\

int ext4_fsymlink(const char *target, const char *path);

 \
\
\
\
\
\

int ext4_mknod(const char *path, int filetype, uint32_t dev);

 \
\
\
\
\
\
\

int ext4_readlink(const char *path, char *buf, size_t bufsize, size_t *rcnt);

 \
\
\
\
\
\
\
\

int ext4_setxattr(const char *path, const char *name, size_t name_len,
		  const void *data, size_t data_size);

 \
\
\
\
\
\
\
\

int ext4_getxattr(const char *path, const char *name, size_t name_len,
		  void *buf, size_t buf_size, size_t *data_size);

 \
\
\
\
\
\
\

int ext4_listxattr(const char *path, char *list, size_t size, size_t *ret_size);

 \
\
\
\
\
\

int ext4_removexattr(const char *path, const char *name, size_t name_len);


 

 \
\
\
\

int ext4_dir_rm(const char *path);

 \
\
\
\
\

int ext4_dir_mv(const char *path, const char *new_path);

 \
\
\
\

int ext4_dir_mk(const char *path);

 \
\
\
\
\

int ext4_dir_open(ext4_dir *dir, const char *path);

 \
\
\
\

int ext4_dir_close(ext4_dir *dir);

 \
\
\
\

const ext4_direntry *ext4_dir_entry_next(ext4_dir *dir);

 \
\

void ext4_dir_entry_rewind(ext4_dir *dir);


#ifdef __cplusplus
}
#endif

#endif  

 \
\

