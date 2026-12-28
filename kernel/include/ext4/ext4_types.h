 \
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\


 \
\

 \
\
\


#ifndef EXT4_TYPES_H_
#define EXT4_TYPES_H_

#ifdef __cplusplus
extern "C" {
#endif

#include <ext4_config.h>
#include <ext4_blockdev.h>
#include <misc/tree.h>

#include <stddef.h>
#include <stdint.h>

 \
\

typedef uint32_t ext4_lblk_t;
typedef uint64_t ext4_fsblk_t;


#define EXT4_CHECKSUM_CRC32C 1

#define UUID_SIZE 16

#pragma pack(push, 1)

 \
\

struct ext4_sblock {
	uint32_t inodes_count;		    
	uint32_t blocks_count_lo;	   
	uint32_t reserved_blocks_count_lo;  
	uint32_t free_blocks_count_lo;      
	uint32_t free_inodes_count;	 
	uint32_t first_data_block;	  
	uint32_t log_block_size;	    
	uint32_t log_cluster_size;	  
	uint32_t blocks_per_group;	  
	uint32_t frags_per_group;	   
	uint32_t inodes_per_group;	  
	uint32_t mount_time;		    
	uint32_t write_time;		    
	uint16_t mount_count;		    
	uint16_t max_mount_count;	   
	uint16_t magic;			    
	uint16_t state;			    
	uint16_t errors;		    
	uint16_t minor_rev_level;	   
	uint32_t last_check_time;	   
	uint32_t check_interval;	    
	uint32_t creator_os;		    
	uint32_t rev_level;		    
	uint16_t def_resuid;		    
	uint16_t def_resgid;		    

	 
	uint32_t first_inode;	  
	uint16_t inode_size;	   
	uint16_t block_group_index;    
	uint32_t features_compatible;  
	uint32_t features_incompatible;   
	uint32_t features_read_only;      
	uint8_t uuid[UUID_SIZE];		  
	char volume_name[16];		  
	char last_mounted[64];		  
	uint32_t algorithm_usage_bitmap;  

	 \
\
\

	uint8_t s_prealloc_blocks;  
	uint8_t s_prealloc_dir_blocks;   
	uint16_t s_reserved_gdt_blocks;  

	 \
\

	uint8_t journal_uuid[UUID_SIZE];       
	uint32_t journal_inode_number;  
	uint32_t journal_dev;	   
	uint32_t last_orphan;	   
	uint32_t hash_seed[4];	  
	uint8_t default_hash_version;   
	uint8_t journal_backup_type;
	uint16_t desc_size;	   
	uint32_t default_mount_opts;  
	uint32_t first_meta_bg;       
	uint32_t mkfs_time;	   
	uint32_t journal_blocks[17];  

	 
	uint32_t blocks_count_hi;	   
	uint32_t reserved_blocks_count_hi;  
	uint32_t free_blocks_count_hi;      
	uint16_t min_extra_isize;     
	uint16_t want_extra_isize;    
	uint32_t flags;		      
	uint16_t raid_stride;	 
	uint16_t mmp_interval;        
	uint64_t mmp_block;	   
	uint32_t raid_stripe_width;   
	uint8_t log_groups_per_flex;  
	uint8_t checksum_type;
	uint16_t reserved_pad;
	uint64_t kbytes_written;  
	uint32_t snapshot_inum;   
	uint32_t snapshot_id;     
	uint64_t
	    snapshot_r_blocks_count;  \

	uint32_t
	    snapshot_list;  \

	uint32_t error_count;	  
	uint32_t first_error_time;     
	uint32_t first_error_ino;      
	uint64_t first_error_block;    
	uint8_t first_error_func[32];  
	uint32_t first_error_line;     
	uint32_t last_error_time;      
	uint32_t last_error_ino;       
	uint32_t last_error_line;      
	uint64_t last_error_block;     
	uint8_t last_error_func[32];   
	uint8_t mount_opts[64];
	uint32_t usr_quota_inum;	 
	uint32_t grp_quota_inum;	 
	uint32_t overhead_clusters;	 
	uint32_t backup_bgs[2];	 
	uint8_t  encrypt_algos[4];	 
	uint8_t  encrypt_pw_salt[16];	 
	uint32_t lpf_ino;		 
	uint32_t prj_quota_inum;
	uint32_t checksum_seed;
	uint32_t padding[98];
	uint32_t checksum;		 
};

#pragma pack(pop)

#define EXT4_SUPERBLOCK_MAGIC 0xEF53
#define EXT4_SUPERBLOCK_SIZE 1024
#define EXT4_SUPERBLOCK_OFFSET 1024

#define EXT4_SUPERBLOCK_OS_LINUX 0
#define EXT4_SUPERBLOCK_OS_HURD 1

 \
\

#define EXT4_SUPERBLOCK_FLAGS_SIGNED_HASH 0x0001
#define EXT4_SUPERBLOCK_FLAGS_UNSIGNED_HASH 0x0002
#define EXT4_SUPERBLOCK_FLAGS_TEST_FILESYS 0x0004
 \
\

#define EXT4_SUPERBLOCK_STATE_VALID_FS 0x0001   
#define EXT4_SUPERBLOCK_STATE_ERROR_FS 0x0002   
#define EXT4_SUPERBLOCK_STATE_ORPHAN_FS 0x0004  

 \
\

#define EXT4_SUPERBLOCK_ERRORS_CONTINUE 1  
#define EXT4_SUPERBLOCK_ERRORS_RO 2        
#define EXT4_SUPERBLOCK_ERRORS_PANIC 3     
#define EXT4_SUPERBLOCK_ERRORS_DEFAULT EXT4_ERRORS_CONTINUE

 \
\

#define EXT4_FCOM_DIR_PREALLOC 0x0001
#define EXT4_FCOM_IMAGIC_INODES 0x0002
#define EXT4_FCOM_HAS_JOURNAL 0x0004
#define EXT4_FCOM_EXT_ATTR 0x0008
#define EXT4_FCOM_RESIZE_INODE 0x0010
#define EXT4_FCOM_DIR_INDEX 0x0020

 \
\

#define EXT4_FRO_COM_SPARSE_SUPER 0x0001
#define EXT4_FRO_COM_LARGE_FILE 0x0002
#define EXT4_FRO_COM_BTREE_DIR 0x0004
#define EXT4_FRO_COM_HUGE_FILE 0x0008
#define EXT4_FRO_COM_GDT_CSUM 0x0010
#define EXT4_FRO_COM_DIR_NLINK 0x0020
#define EXT4_FRO_COM_EXTRA_ISIZE 0x0040
#define EXT4_FRO_COM_QUOTA 0x0100
#define EXT4_FRO_COM_BIGALLOC 0x0200
#define EXT4_FRO_COM_METADATA_CSUM 0x0400

 \
\

#define EXT4_FINCOM_COMPRESSION 0x0001
#define EXT4_FINCOM_FILETYPE 0x0002
#define EXT4_FINCOM_RECOVER 0x0004      
#define EXT4_FINCOM_JOURNAL_DEV 0x0008  
#define EXT4_FINCOM_META_BG 0x0010
#define EXT4_FINCOM_EXTENTS 0x0040  
#define EXT4_FINCOM_64BIT 0x0080
#define EXT4_FINCOM_MMP 0x0100
#define EXT4_FINCOM_FLEX_BG 0x0200
#define EXT4_FINCOM_EA_INODE 0x0400	  
#define EXT4_FINCOM_DIRDATA 0x1000	   
#define EXT4_FINCOM_BG_USE_META_CSUM 0x2000  
#define EXT4_FINCOM_LARGEDIR 0x4000	  
#define EXT4_FINCOM_INLINE_DATA 0x8000       

 \
\

#define EXT2_SUPPORTED_FCOM 0x0000

#define EXT2_SUPPORTED_FINCOM                                   \
	(EXT4_FINCOM_FILETYPE | EXT4_FINCOM_META_BG)

#define EXT2_SUPPORTED_FRO_COM                                  \
	(EXT4_FRO_COM_SPARSE_SUPER |                            \
	 EXT4_FRO_COM_LARGE_FILE)

 \
\

#define EXT3_SUPPORTED_FCOM (EXT4_FCOM_DIR_INDEX)

#define EXT3_SUPPORTED_FINCOM                                 \
	(EXT4_FINCOM_FILETYPE | EXT4_FINCOM_META_BG)

#define EXT3_SUPPORTED_FRO_COM                                \
	(EXT4_FRO_COM_SPARSE_SUPER | EXT4_FRO_COM_LARGE_FILE)

 \
\

#define EXT4_SUPPORTED_FCOM (EXT4_FCOM_DIR_INDEX)

#define EXT4_SUPPORTED_FINCOM                              \
	(EXT4_FINCOM_FILETYPE | EXT4_FINCOM_META_BG |      \
	 EXT4_FINCOM_EXTENTS | EXT4_FINCOM_FLEX_BG |       \
	 EXT4_FINCOM_64BIT | EXT4_FINCOM_INLINE_DATA | \
	 EXT4_FINCOM_BG_USE_META_CSUM)

#define EXT4_SUPPORTED_FRO_COM                             \
	(EXT4_FRO_COM_SPARSE_SUPER |                       \
	 EXT4_FRO_COM_METADATA_CSUM |                      \
	 EXT4_FRO_COM_LARGE_FILE | EXT4_FRO_COM_GDT_CSUM | \
	 EXT4_FRO_COM_DIR_NLINK |                          \
	 EXT4_FRO_COM_EXTRA_ISIZE | EXT4_FRO_COM_HUGE_FILE)

 \
\
\
\

#define EXT_FINCOM_IGNORED                                 \
	EXT4_FINCOM_RECOVER | EXT4_FINCOM_MMP

#if 0
 
#define EXT4_SUPPORTED_FINCOM
                     (EXT4_FINCOM_INLINE_DATA)

 
#define EXT4_SUPPORTED_FRO_COM
                     EXT4_FRO_COM_BIGALLOC |\
                     EXT4_FRO_COM_QUOTA)
#endif


 
#define EXT4_BLOCK_GROUP_INODE_UNINIT 0x0001
 
#define EXT4_BLOCK_GROUP_BLOCK_UNINIT 0x0002
 
#define EXT4_BLOCK_GROUP_ITABLE_ZEROED 0x0004

 \
\

struct ext4_bgroup {
	uint32_t block_bitmap_lo;	     
	uint32_t inode_bitmap_lo;	     
	uint32_t inode_table_first_block_lo;  
	uint16_t free_blocks_count_lo;        
	uint16_t free_inodes_count_lo;        
	uint16_t used_dirs_count_lo;	  
	uint16_t flags;		        
	uint32_t exclude_bitmap_lo;     
	uint16_t block_bitmap_csum_lo;  
	uint16_t inode_bitmap_csum_lo;  
	uint16_t itable_unused_lo;      
	uint16_t checksum;	      

	uint32_t block_bitmap_hi;	     
	uint32_t inode_bitmap_hi;	     
	uint32_t inode_table_first_block_hi;  
	uint16_t free_blocks_count_hi;        
	uint16_t free_inodes_count_hi;        
	uint16_t used_dirs_count_hi;	  
	uint16_t itable_unused_hi;	    
	uint32_t exclude_bitmap_hi;	   
	uint16_t block_bitmap_csum_hi;  
	uint16_t inode_bitmap_csum_hi;  
	uint32_t reserved;	      
};


#define EXT4_MIN_BLOCK_GROUP_DESCRIPTOR_SIZE 32
#define EXT4_MAX_BLOCK_GROUP_DESCRIPTOR_SIZE 64

#define EXT4_MIN_BLOCK_SIZE 1024   
#define EXT4_MAX_BLOCK_SIZE 65536  
#define EXT4_MIN_BLOCK_LOG_SIZE 10
#define EXT4_MAX_BLOCK_LOG_SIZE 16
 
#define EXT4_MAX_CLUSTER_LOG_SIZE 30
#define EXT4_REV0_INODE_SIZE 128

#define EXT4_INODE_BLOCK_SIZE 512

#define EXT4_INODE_DIRECT_BLOCK_COUNT 12
#define EXT4_INODE_INDIRECT_BLOCK EXT4_INODE_DIRECT_BLOCK_COUNT
#define EXT4_INODE_DOUBLE_INDIRECT_BLOCK (EXT4_INODE_INDIRECT_BLOCK + 1)
#define EXT4_INODE_TRIPPLE_INDIRECT_BLOCK (EXT4_INODE_DOUBLE_INDIRECT_BLOCK + 1)
#define EXT4_INODE_BLOCKS (EXT4_INODE_TRIPPLE_INDIRECT_BLOCK + 1)
#define EXT4_INODE_INDIRECT_BLOCK_COUNT                                        \
	(EXT4_INODE_BLOCKS - EXT4_INODE_DIRECT_BLOCK_COUNT)

#pragma pack(push, 1)

 \
\

struct ext4_inode {
	uint16_t mode;		     
	uint16_t uid;		     
	uint32_t size_lo;	    
	uint32_t access_time;        
	uint32_t change_inode_time;  
	uint32_t modification_time;  
	uint32_t deletion_time;      
	uint16_t gid;		     
	uint16_t links_count;        
	uint32_t blocks_count_lo;    
	uint32_t flags;		     
	uint32_t unused_osd1;        
	uint32_t blocks[EXT4_INODE_BLOCKS];  
	uint32_t generation;		     
	uint32_t file_acl_lo;		     
	uint32_t size_hi;
	uint32_t obso_faddr;  

	union {
		struct {
			uint16_t blocks_high;
			uint16_t file_acl_high;
			uint16_t uid_high;
			uint16_t gid_high;
			uint16_t checksum_lo;  
			uint16_t reserved2;
		} linux2;
		struct {
			uint16_t reserved1;
			uint16_t mode_high;
			uint16_t uid_high;
			uint16_t gid_high;
			uint32_t author;
		} hurd2;
	} osd2;

	uint16_t extra_isize;
	uint16_t checksum_hi;	 
	uint32_t ctime_extra;  
	uint32_t mtime_extra;  
	uint32_t atime_extra;  
	uint32_t crtime;       
	uint32_t
	    crtime_extra;     
	uint32_t version_hi;  
};

#pragma pack(pop)

#define EXT4_INODE_MODE_FIFO 0x1000
#define EXT4_INODE_MODE_CHARDEV 0x2000
#define EXT4_INODE_MODE_DIRECTORY 0x4000
#define EXT4_INODE_MODE_BLOCKDEV 0x6000
#define EXT4_INODE_MODE_FILE 0x8000
#define EXT4_INODE_MODE_SOFTLINK 0xA000
#define EXT4_INODE_MODE_SOCKET 0xC000
#define EXT4_INODE_MODE_TYPE_MASK 0xF000

 \
\

#define EXT4_INODE_FLAG_SECRM 0x00000001      
#define EXT4_INODE_FLAG_UNRM 0x00000002       
#define EXT4_INODE_FLAG_COMPR 0x00000004      
#define EXT4_INODE_FLAG_SYNC 0x00000008       
#define EXT4_INODE_FLAG_IMMUTABLE 0x00000010  
#define EXT4_INODE_FLAG_APPEND 0x00000020   
#define EXT4_INODE_FLAG_NODUMP 0x00000040   
#define EXT4_INODE_FLAG_NOATIME 0x00000080  

 
#define EXT4_INODE_FLAG_DIRTY 0x00000100
#define EXT4_INODE_FLAG_COMPRBLK                                               \
	0x00000200			    
#define EXT4_INODE_FLAG_NOCOMPR 0x00000400  
#define EXT4_INODE_FLAG_ECOMPR 0x00000800   

#define EXT4_INODE_FLAG_INDEX 0x00001000   
#define EXT4_INODE_FLAG_IMAGIC 0x00002000  
#define EXT4_INODE_FLAG_JOURNAL_DATA                                           \
	0x00004000			   
#define EXT4_INODE_FLAG_NOTAIL 0x00008000  
#define EXT4_INODE_FLAG_DIRSYNC                                                \
	0x00010000  
#define EXT4_INODE_FLAG_TOPDIR 0x00020000     
#define EXT4_INODE_FLAG_HUGE_FILE 0x00040000  
#define EXT4_INODE_FLAG_EXTENTS 0x00080000    
#define EXT4_INODE_FLAG_EA_INODE 0x00200000   
#define EXT4_INODE_FLAG_EOFBLOCKS 0x00400000  
#define EXT4_INODE_FLAG_INLINE_DATA 0x10000000  
#define EXT4_INODE_FLAG_RESERVED 0x80000000   

#define EXT4_INODE_ROOT_INDEX 2


#define EXT4_DIRECTORY_FILENAME_LEN 255

 
enum { EXT4_DE_UNKNOWN = 0,
       EXT4_DE_REG_FILE,
       EXT4_DE_DIR,
       EXT4_DE_CHRDEV,
       EXT4_DE_BLKDEV,
       EXT4_DE_FIFO,
       EXT4_DE_SOCK,
       EXT4_DE_SYMLINK };

#define EXT4_DIRENTRY_DIR_CSUM 0xDE

#pragma pack(push, 1)

union ext4_dir_en_internal {
	uint8_t name_length_high;  
	uint8_t inode_type;        
};

 \
\

struct ext4_dir_en {
	uint32_t inode;	 
	uint16_t entry_len;  
	uint8_t name_len;    

	union ext4_dir_en_internal in;
	uint8_t name[];  
};

 

struct ext4_dir_idx_climit {
	uint16_t limit;
	uint16_t count;
};

struct ext4_dir_idx_dot_en {
	uint32_t inode;
	uint16_t entry_length;
	uint8_t name_length;
	uint8_t inode_type;
	uint8_t name[4];
};

struct ext4_dir_idx_rinfo {
	uint32_t reserved_zero;
	uint8_t hash_version;
	uint8_t info_length;
	uint8_t indirect_levels;
	uint8_t unused_flags;
};

struct ext4_dir_idx_entry {
	uint32_t hash;
	uint32_t block;
};

struct ext4_dir_idx_root {
	struct ext4_dir_idx_dot_en dots[2];
	struct ext4_dir_idx_rinfo info;
	struct ext4_dir_idx_entry en[];
};

struct ext4_fake_dir_entry {
	uint32_t inode;
	uint16_t entry_length;
	uint8_t name_length;
	uint8_t inode_type;
};

struct ext4_dir_idx_node {
	struct ext4_fake_dir_entry fake;
	struct ext4_dir_idx_entry entries[];
};

 \
\

struct ext4_dir_idx_tail {
	uint32_t reserved;
	uint32_t checksum;	 
};

 \
\
\

struct ext4_dir_entry_tail {
	uint32_t reserved_zero1;	 
	uint16_t rec_len;		 
	uint8_t reserved_zero2;	 
	uint8_t reserved_ft;	 
	uint32_t checksum;		 
};

#pragma pack(pop)

#define EXT4_DIRENT_TAIL(block, blocksize) \
	((struct ext4_dir_entry_tail *)(((char *)(block)) + ((blocksize) - \
					sizeof(struct ext4_dir_entry_tail))))

#define EXT4_ERR_BAD_DX_DIR (-25000)

#define EXT4_LINK_MAX 65000

#define EXT4_BAD_INO 1
#define EXT4_ROOT_INO 2
#define EXT4_BOOT_LOADER_INO 5
#define EXT4_UNDEL_DIR_INO 6
#define EXT4_RESIZE_INO 7
#define EXT4_JOURNAL_INO 8

#define EXT4_GOOD_OLD_FIRST_INO 11
#define EXT_MAX_BLOCKS (ext4_lblk_t) (-1)
#define IN_RANGE(b, first, len)	((b) >= (first) && (b) <= (first) + (len) - 1)


 

 
#define EXT2_HTREE_LEGACY 0
#define EXT2_HTREE_HALF_MD4 1
#define EXT2_HTREE_TEA 2
#define EXT2_HTREE_LEGACY_UNSIGNED 3
#define EXT2_HTREE_HALF_MD4_UNSIGNED 4
#define EXT2_HTREE_TEA_UNSIGNED 5

#define EXT2_HTREE_EOF 0x7FFFFFFFUL

#define EXT4_GOOD_OLD_INODE_SIZE	128

 

 \
\


#define JBD_MAGIC_NUMBER 0xc03b3998U  

 \
\


#define JBD_DESCRIPTOR_BLOCK	1
#define JBD_COMMIT_BLOCK	2
#define JBD_SUPERBLOCK		3
#define JBD_SUPERBLOCK_V2	4
#define JBD_REVOKE_BLOCK	5

#pragma pack(push, 1)

 \
\

struct jbd_bhdr {
	uint32_t		magic;
	uint32_t		blocktype;
	uint32_t		sequence;
};

#pragma pack(pop)

 \
\

#define JBD_CRC32_CHKSUM   1
#define JBD_MD5_CHKSUM     2
#define JBD_SHA1_CHKSUM    3
#define JBD_CRC32C_CHKSUM  4

#define JBD_CRC32_CHKSUM_SIZE 4

#define JBD_CHECKSUM_BYTES (32 / sizeof(uint32_t))

#pragma pack(push, 1)

 \
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\
\


struct jbd_commit_header {
	struct jbd_bhdr header;
	uint8_t chksum_type;
	uint8_t chksum_size;
	uint8_t padding[2];
	uint32_t		chksum[JBD_CHECKSUM_BYTES];
	uint64_t		commit_sec;
	uint32_t		commit_nsec;
};

 \
\

struct jbd_block_tag3 {
	uint32_t		blocknr;	 
	uint32_t		flags;	 
	uint32_t		blocknr_high;  
	uint32_t		checksum;	 
};

struct jbd_block_tag {
	uint32_t		blocknr;	 
	uint16_t		checksum;	 
	uint16_t		flags;	 
	uint32_t		blocknr_high;  
};

#pragma pack(pop)

 
#define JBD_FLAG_ESCAPE		1	 
#define JBD_FLAG_SAME_UUID	2	 
#define JBD_FLAG_DELETED	4	 
#define JBD_FLAG_LAST_TAG	8	 

#pragma pack(push, 1)

 
struct jbd_block_tail {
	uint32_t	checksum;
};

 \
\
\

struct jbd_revoke_header {
	struct jbd_bhdr  header;
	uint32_t	 count;	 
};

 
struct jbd_revoke_tail {
	uint32_t		checksum;
};

#pragma pack(pop)

#define JBD_USERS_MAX 48
#define JBD_USERS_SIZE (UUID_SIZE * JBD_USERS_MAX)

#pragma pack(push, 1)

 \
\

struct jbd_sb {
 
	struct jbd_bhdr header;

 
	 
	uint32_t	blocksize;		 
	uint32_t	maxlen;		 
	uint32_t	first;		 

 
	 
	uint32_t	sequence;		 
	uint32_t	start;		 

 
	 
	int32_t 	error_val;

 
	 
	uint32_t	feature_compat; 	 
	uint32_t	feature_incompat; 	 
	uint32_t	feature_ro_compat; 	 
 
	uint8_t 	uuid[UUID_SIZE];		 

 
	uint32_t	nr_users;		 

	uint32_t	dynsuper;		 

 
	uint32_t	max_transaction;	 
	uint32_t	max_trandata;	 

 
	uint8_t 	checksum_type;	 
	uint8_t 	padding2[3];
	uint32_t	padding[42];
	uint32_t	checksum;		 

 
	uint8_t 	users[JBD_USERS_SIZE];		 

 
};

#pragma pack(pop)

#define JBD_SUPERBLOCK_SIZE sizeof(struct jbd_sb)

#define JBD_HAS_COMPAT_FEATURE(jsb,mask)					\
	((jsb)->header.blocktype >= to_be32(2) &&				\
	 ((jsb)->feature_compat & to_be32((mask))))
#define JBD_HAS_RO_COMPAT_FEATURE(jsb,mask)				\
	((jsb)->header.blocktype >= to_be32(2) &&				\
	 ((jsb)->feature_ro_compat & to_be32((mask))))
#define JBD_HAS_INCOMPAT_FEATURE(jsb,mask)				\
	((jsb)->header.blocktype >= to_be32(2) &&				\
	 ((jsb)->feature_incompat & to_be32((mask))))

#define JBD_FEATURE_COMPAT_CHECKSUM	0x00000001

#define JBD_FEATURE_INCOMPAT_REVOKE		0x00000001
#define JBD_FEATURE_INCOMPAT_64BIT		0x00000002
#define JBD_FEATURE_INCOMPAT_ASYNC_COMMIT	0x00000004
#define JBD_FEATURE_INCOMPAT_CSUM_V2		0x00000008
#define JBD_FEATURE_INCOMPAT_CSUM_V3		0x00000010

 
#define JBD_KNOWN_COMPAT_FEATURES	0
#define JBD_KNOWN_ROCOMPAT_FEATURES	0
#define JBD_KNOWN_INCOMPAT_FEATURES	(JBD_FEATURE_INCOMPAT_REVOKE|\
					 JBD_FEATURE_INCOMPAT_ASYNC_COMMIT|\
					 JBD_FEATURE_INCOMPAT_64BIT|\
					 JBD_FEATURE_INCOMPAT_CSUM_V2|\
					 JBD_FEATURE_INCOMPAT_CSUM_V3)

 

#define EXT4_CRC32_INIT (0xFFFFFFFFUL)

 

#ifdef __cplusplus
}
#endif


#if CONFIG_USE_USER_MALLOC

#define ext4_malloc  ext4_user_malloc
#define ext4_calloc  ext4_user_calloc
#define ext4_realloc ext4_user_realloc
#define ext4_free    ext4_user_free

#else

#define ext4_malloc  malloc
#define ext4_calloc  calloc
#define ext4_realloc realloc
#define ext4_free    free

#endif


#endif  

 \
\

