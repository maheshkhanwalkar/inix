/*
 * ext2fs: the ext2, ext3 and ext4 file systems (see ext2fs.c).
 *
 * Shared between the parts of the server:
 *   csum.c     checksums: CRC32C (metadata_csum) and CRC16 (uninit_bg)
 *   group.c    the superblock and block groups: allocation, write-back
 *   inode.c    inodes, block maps (indirect and extents) and file data
 *   extent.c   extent trees (ext4)
 *   dir.c      directories
 *   journal.c  the journal (ext3, ext4): recovery, and a transaction
 *              for each commit
 *   ext2fs.c   paths, the file system operations and mounting
 */
#ifndef _EXT2FS_H_
#define _EXT2FS_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <inix/bcache.h>

#define EXT2_MAGIC       0xef53
#define ROOT_INO         2
#define NDIR_BLOCKS      12
#define IND_BLOCK        12             /* i_block[] slots of the indirect trees */
#define DIND_BLOCK       13
#define TIND_BLOCK       14
#define LINK_MAX_COUNT   65000

/* Feature flags. */
#define COMPAT_HAS_JOURNAL      0x0004
#define COMPAT_EXT_ATTR         0x0008
#define COMPAT_SPARSE_SUPER2    0x0200
#define INCOMPAT_FILETYPE       0x0002
#define INCOMPAT_RECOVER        0x0004  /* the journal holds transactions */
#define INCOMPAT_JOURNAL_DEV    0x0008
#define INCOMPAT_EXTENTS        0x0040
#define INCOMPAT_64BIT          0x0080
#define INCOMPAT_FLEX_BG        0x0200
#define INCOMPAT_CSUM_SEED      0x2000
#define INCOMPAT_LARGEDIR       0x4000
#define RO_COMPAT_SPARSE_SUPER  0x0001
#define RO_COMPAT_LARGE_FILE    0x0002
#define RO_COMPAT_HUGE_FILE     0x0008
#define RO_COMPAT_GDT_CSUM      0x0010  /* uninit_bg: CRC16 descriptors */
#define RO_COMPAT_DIR_NLINK     0x0020
#define RO_COMPAT_EXTRA_ISIZE   0x0040
#define RO_COMPAT_METADATA_CSUM 0x0400
#define RO_COMPAT_ORPHAN_PRESENT 0x10000

#define STATE_VALID      0x0001         /* cleanly unmounted */
#define STATE_ERROR      0x0002         /* damage found: check it (fsck.ext2) */

/* Group descriptor flags (with group checksums). */
#define BG_INODE_UNINIT  0x0001         /* inode bitmap not initialized */
#define BG_BLOCK_UNINIT  0x0002         /* block bitmap not initialized */

/* Inode flags. */
#define INDEX_FL         0x00001000     /* hashed directory (htree) */
#define HUGE_FILE_FL     0x00040000     /* i_blocks in file system blocks */
#define EXTENTS_FL       0x00080000
#define INLINE_DATA_FL   0x10000000

/* Directory entry file types (with INCOMPAT_FILETYPE). */
enum { FT_UNKNOWN, FT_REG, FT_DIR, FT_CHR, FT_BLK, FT_FIFO, FT_SOCK, FT_SYMLINK };

struct ext2_super {
	uint32_t inodes_count, blocks_count_lo, r_blocks_count_lo;
	uint32_t free_blocks_lo, free_inodes, first_data_block;
	uint32_t log_block_size, log_cluster_size;
	uint32_t blocks_per_group, clusters_per_group, inodes_per_group;
	uint32_t mtime, wtime;
	uint16_t mnt_count, max_mnt_count, magic, state, errors, minor_rev;
	uint32_t lastcheck, checkinterval, creator_os, rev_level;
	uint16_t def_resuid, def_resgid;
	/* Revision 1. */
	uint32_t first_ino;
	uint16_t inode_size, block_group_nr;
	uint32_t feature_compat, feature_incompat, feature_ro_compat;
	uint8_t uuid[16];
	char volume_name[16], last_mounted[64];
	uint32_t algo_bitmap;
	uint8_t prealloc_blocks, prealloc_dir_blocks;
	uint16_t reserved_gdt_blocks;
	uint8_t journal_uuid[16];
	uint32_t journal_inum, journal_dev, last_orphan, hash_seed[4];
	uint8_t def_hash_version, jnl_backup_type;
	uint16_t desc_size;
	uint32_t default_mount_opts, first_meta_bg, mkfs_time, jnl_blocks[17];
	/* 64-bit and ext4. */
	uint32_t blocks_count_hi, r_blocks_count_hi, free_blocks_hi;
	uint16_t min_extra_isize, want_extra_isize;
	uint32_t flags;
	uint16_t raid_stride, mmp_interval;
	uint64_t mmp_block;
	uint32_t raid_stripe_width;
	uint8_t log_groups_per_flex, checksum_type, encryption_level, pad;
	uint64_t kbytes_written;
	uint8_t rest1[0x24c - 0x180];
	uint32_t backup_bgs[2];         /* with sparse_super2 */
	uint8_t rest2[0x270 - 0x254];
	uint32_t checksum_seed;         /* with INCOMPAT_CSUM_SEED */
	uint8_t rest3[0x3fc - 0x274];
	uint32_t checksum;              /* CRC32C of the rest (metadata_csum) */
};
_Static_assert(offsetof(struct ext2_super, magic) == 0x38, "superblock layout");
_Static_assert(offsetof(struct ext2_super, desc_size) == 0xfe, "superblock layout");
_Static_assert(offsetof(struct ext2_super, checksum_type) == 0x175, "superblock layout");
_Static_assert(offsetof(struct ext2_super, checksum_seed) == 0x270, "superblock layout");
_Static_assert(sizeof(struct ext2_super) == 1024, "superblock size");

/* A group descriptor; the second half exists with INCOMPAT_64BIT. */
struct ext2_gd {
	uint32_t block_bitmap, inode_bitmap, inode_table;
	uint16_t free_blocks, free_inodes, used_dirs, flags;
	uint32_t exclude_bitmap;
	uint16_t block_bitmap_csum, inode_bitmap_csum, itable_unused, checksum;
	uint32_t block_bitmap_hi, inode_bitmap_hi, inode_table_hi;
	uint16_t free_blocks_hi, free_inodes_hi, used_dirs_hi, itable_unused_hi;
	uint32_t exclude_bitmap_hi;
	uint16_t block_bitmap_csum_hi, inode_bitmap_csum_hi;
	uint32_t reserved;
};
_Static_assert(sizeof(struct ext2_gd) == 64, "group descriptor size");

/* The first 128 bytes of an inode (a large one goes on: struct fs_node). */
struct ext2_inode {
	uint16_t mode, uid;
	uint32_t size_lo, atime, ctime, mtime, dtime;
	uint16_t gid, links_count;
	uint32_t blocks_lo, flags, osd1;
	uint32_t block[15];
	uint32_t generation, file_acl_lo, size_hi, faddr;
	uint16_t blocks_hi, file_acl_hi, uid_hi, gid_hi, checksum_lo, reserved;
};
_Static_assert(sizeof(struct ext2_inode) == 128, "inode size");
/* In the large part: its size, and the high half of the checksum. */
#define I_EXTRA_ISIZE    0x80
#define I_CHECKSUM_HI    0x82

struct ext2_dirent {
	uint32_t inode;
	uint16_t rec_len;
	uint8_t name_len, file_type;
	char name[];
};
#define DIR_TAIL_FT      0xde           /* file_type of a leaf block's checksum tail */
#define DIR_TAIL_SIZE    12

/* Extents (ext4): a header, then index or leaf entries. */
struct ext4_extent_header {
	uint16_t magic, entries, max, depth;
	uint32_t generation;
};
#define EXT4_EXT_MAGIC 0xf30a
struct ext4_extent {
	uint32_t block;                 /* first logical block */
	uint16_t len;                   /* > 32768: uninitialized (reads as zeros) */
	uint16_t start_hi;
	uint32_t start_lo;
};
struct ext4_extent_idx {
	uint32_t block;
	uint32_t leaf_lo;
	uint16_t leaf_hi, unused;
};

/*
 * An inode in use, or kept unused (inode.c): its first 128 bytes, then
 * the rest of a large inode.
 */
struct fs_node {
	struct fs_node *next;           /* in its hash chain */
	struct fs_node *idle_prev, *idle_next;  /* unused: on the idle list */
	int refs;
	uint32_t ino;
	struct ext2_inode in;
	uint8_t extra[];
};
_Static_assert(offsetof(struct fs_node, extra) == offsetof(struct fs_node, in) + 128,
	       "an inode is contiguous in its node");

/* ------------------------------------------------- the mounted file system */

extern struct bdev dev;
extern struct ext2_super sb;
extern struct ext2_gd *gds;
extern uint32_t ngroups;
extern unsigned bs;                     /* block size */
extern unsigned desc_size, inode_size;
extern uint64_t nblocks;
extern bool readonly, sb_dirty;
extern bool metadata_csum;              /* CRC32C on everything */
extern bool group_csum;                 /* descriptors checksummed; uninit groups */
extern uint32_t csum_seed;

static inline bool has_incompat(uint32_t f) { return sb.feature_incompat & f; }
static inline bool has_ro_compat(uint32_t f) { return sb.feature_ro_compat & f; }
static inline bool has_compat(uint32_t f) { return sb.feature_compat & f; }
uint32_t now(void);
int damaged(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* csum.c */
void csum_init(void);                   /* (before any other thread runs) */
uint32_t crc32c(uint32_t crc, const void *buf, size_t len);    /* raw: no final xor */
uint32_t crc16(uint32_t crc, const void *buf, size_t len);
uint32_t super_csum(const struct ext2_super *s);
uint16_t gd_csum(uint32_t g, const struct ext2_gd *gd);
uint32_t inode_seed(uint32_t ino, uint32_t gen);
uint32_t inode_csum(uint32_t ino, const void *raw);
bool inode_csum_ok(uint32_t ino, const void *raw);
void inode_csum_set(uint32_t ino, void *raw);
void extent_block_csum_set(const struct fs_node *n, void *block);
bool extent_block_csum_ok(const struct fs_node *n, const void *block);
bool dir_block_has_tail(const void *block);
void dir_block_csum_set(const struct fs_node *dir, void *block);
bool dir_block_csum_ok(const struct fs_node *dir, const void *block);
void xattr_block_csum_set(uint64_t blk, void *block);

/* group.c */
uint64_t gd_block_bitmap(const struct ext2_gd *g);
uint64_t gd_inode_bitmap(const struct ext2_gd *g);
uint64_t gd_inode_table(const struct ext2_gd *g);
int groups_load(void);
int block_alloc(uint64_t goal, uint64_t *out);
int block_free(uint64_t blk);           /* (free from the next commit) */
uint64_t blocks_freed(void);
int inode_alloc(uint32_t dir_ino, bool is_dir, uint32_t *out);
int inode_free(uint32_t ino, bool is_dir);
uint64_t free_blocks_count(void);
int groups_write(void);                 /* for a commit: descriptors, superblock, frees */
int super_write(void);

/* inode.c */
uint64_t inode_off(uint32_t ino);
int inode_read(uint32_t ino, struct ext2_inode *in);
int inode_write(struct fs_node *n);
struct fs_node *node_get(uint32_t ino, int *err);
struct fs_node *node_new(uint32_t ino);
void node_unlist(struct fs_node *n);
bool node_put(struct fs_node *n);
uint64_t isize(const struct ext2_inode *in);
void set_isize(struct ext2_inode *in, uint64_t size);
void iblocks_add(struct fs_node *n, int64_t blocks);
bool fast_symlink(const struct fs_node *n);
int bmap(struct fs_node *n, uint64_t lblk, bool alloc, uint64_t *pblk, bool *fresh);
int free_blocks_from(struct fs_node *n, uint64_t keep);
int file_io(struct fs_node *n, uint64_t off, char *buf, size_t len, bool write);
int inode_release(struct fs_node *n);

/* extent.c */
void extent_init(struct fs_node *n);
int extent_bmap(struct fs_node *n, uint64_t lblk, bool alloc, uint64_t *pblk, bool *fresh);
int extent_truncate(struct fs_node *n, uint64_t keep);

/* dcache.c */
int dcache_find(uint32_t dir, const char *name, size_t len, uint32_t *ino);
void dcache_enter(uint32_t dir, const char *name, size_t len, uint32_t ino);
void dcache_drop(uint32_t dir, const char *name, size_t len);
void dcache_purge(uint32_t dir);

/* dir.c */
struct entry {                          /* a directory entry as found by dir_next */
	uint32_t ino;
	uint8_t type;                   /* FT_* (FT_UNKNOWN without the feature) */
	char name[256];
	uint64_t pos;                   /* byte offset in the directory */
};
uint8_t mode_to_ft(uint16_t mode);
int dir_next(struct fs_node *dir, uint64_t *pos, struct entry *e);
int dir_find(struct fs_node *dir, const char *name, size_t len, struct entry *e);
int dir_add(struct fs_node *dir, const char *name, size_t len, uint32_t ino, uint8_t ft);
int dir_remove(struct fs_node *dir, uint64_t pos);
int dir_set_parent(struct fs_node *dir, uint32_t parent);
int dir_empty(struct fs_node *dir);
int dir_init(struct fs_node *dir, uint32_t parent);
void dir_link_inc(struct fs_node *dir);
void dir_link_dec(struct fs_node *dir);

/* journal.c */
extern bool journaling;                 /* each sync is a transaction */
/* Replay the journal: onto the disk, or (readonly) in memory, the disk untouched. */
int journal_recover(bool readonly);
int journal_open(void);
int journal_commit(void);
bool journal_nearly_full(void);

#endif
