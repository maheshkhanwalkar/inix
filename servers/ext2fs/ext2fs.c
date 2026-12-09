/*
 * ext2fs: the second extended file system (and reading ext3/ext4).
 *
 *   ext2fs [-r] blk/sd0p2
 *
 * Layout: the disk is divided into block groups, each with a block
 * bitmap, an inode bitmap and a slice of the inode table; the superblock
 * (at byte 1024) and the group descriptor table that follows it say
 * where.  An inode holds a file's attributes and the map of its blocks:
 * 12 direct block numbers, then a single, a double and a triple indirect
 * block (or, on ext4, a tree of extents).  A directory is a file of
 * variable-length entries: inode, record length, name.
 *
 * What it does with a file system depends on its features:
 *   read-write  ext2, and ext3 with a clean journal (which is left alone)
 *   read-only   extents, 64-bit, huge files, checksums (ext4): writing
 *               would have to maintain them
 *   refused     features it cannot read (a journal needing recovery,
 *               inline data, encryption, meta_bg, ...)
 *
 * Metadata (bitmaps, inodes, directories, indirect blocks) goes through
 * the block cache in file system blocks; file data is transferred
 * directly, in runs of contiguous blocks.
 */
#include <dirent.h>
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <inix/bcache.h>
#include <inix/fs.h>
#include <inix/ipc.h>

#define EXT2_MAGIC       0xef53
#define ROOT_INO         2
#define NDIR_BLOCKS      12
#define IND_BLOCK        12             /* i_block[] slots of the indirect trees */
#define DIND_BLOCK       13
#define TIND_BLOCK       14

/* Feature flags. */
#define COMPAT_HAS_JOURNAL     0x0004
#define INCOMPAT_FILETYPE      0x0002
#define INCOMPAT_RECOVER       0x0004
#define INCOMPAT_EXTENTS       0x0040
#define INCOMPAT_64BIT         0x0080
#define INCOMPAT_FLEX_BG       0x0200
#define INCOMPAT_CSUM_SEED     0x2000
#define INCOMPAT_LARGEDIR      0x4000
#define RO_COMPAT_SPARSE_SUPER 0x0001
#define RO_COMPAT_LARGE_FILE   0x0002
#define RO_COMPAT_HUGE_FILE    0x0008
#define RO_COMPAT_DIR_NLINK    0x0020
#define RO_COMPAT_EXTRA_ISIZE  0x0040

/* What can be read at all, and what can also be written. */
#define INCOMPAT_READ  (INCOMPAT_FILETYPE | INCOMPAT_EXTENTS | INCOMPAT_64BIT | \
			INCOMPAT_FLEX_BG | INCOMPAT_CSUM_SEED | INCOMPAT_LARGEDIR)
#define INCOMPAT_WRITE INCOMPAT_FILETYPE
#define RO_COMPAT_WRITE (RO_COMPAT_SPARSE_SUPER | RO_COMPAT_LARGE_FILE)

#define STATE_VALID      0x0001         /* cleanly unmounted */

/* Inode flags. */
#define INDEX_FL         0x00001000     /* hashed directory (htree) */
#define HUGE_FILE_FL     0x00040000     /* i_blocks in file system blocks */
#define EXTENTS_FL       0x00080000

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
	/* 64-bit. */
	uint32_t blocks_count_hi, r_blocks_count_hi, free_blocks_hi;
	uint8_t rest[1024 - 0x15c];
};
_Static_assert(offsetof(struct ext2_super, magic) == 0x38, "superblock layout");
_Static_assert(offsetof(struct ext2_super, desc_size) == 0xfe, "superblock layout");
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

struct ext2_dirent {
	uint32_t inode;
	uint16_t rec_len;
	uint8_t name_len, file_type;
	char name[];
};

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

/* The mounted file system. */
static struct bdev dev;
static struct ext2_super sb;
static struct ext2_gd *gds;
static uint32_t ngroups;
static unsigned bs;                     /* block size */
static unsigned desc_size, inode_size;
static uint64_t nblocks;
static bool readonly, sb_dirty, *gd_dirty;

/* An inode in use. */
struct fs_node {
	struct fs_node *next;
	int refs;
	uint32_t ino;
	struct ext2_inode in;
};

static struct fs_node *nodes;

/* A directory entry as found by dir_next. */
struct entry {
	uint32_t ino;
	uint8_t type;                   /* FT_* (FT_UNKNOWN without the feature) */
	char name[256];
	uint64_t pos;                   /* byte offset in the directory */
};

/* ------------------------------------------------------------ helpers */

static uint64_t gd_block_bitmap(const struct ext2_gd *g)
{
	return g->block_bitmap | (desc_size >= 64 ? (uint64_t)g->block_bitmap_hi << 32 : 0);
}

static uint64_t gd_inode_bitmap(const struct ext2_gd *g)
{
	return g->inode_bitmap | (desc_size >= 64 ? (uint64_t)g->inode_bitmap_hi << 32 : 0);
}

static uint64_t gd_inode_table(const struct ext2_gd *g)
{
	return g->inode_table | (desc_size >= 64 ? (uint64_t)g->inode_table_hi << 32 : 0);
}

static uint64_t isize(const struct ext2_inode *in)
{
	return in->size_lo | (uint64_t)in->size_hi << 32;
}

static void set_isize(struct ext2_inode *in, uint64_t size)
{
	in->size_lo = size;
	in->size_hi = size >> 32;
}

static bool has_incompat(uint32_t f) { return sb.feature_incompat & f; }

static uint32_t now(void)
{
	return time(NULL);
}

/* --------------------------------------------------- inodes and nodes */

static uint64_t inode_off(uint32_t ino)
{
	uint32_t g = (ino - 1) / sb.inodes_per_group, i = (ino - 1) % sb.inodes_per_group;
	return gd_inode_table(&gds[g]) * bs + (uint64_t)i * inode_size;
}

static int inode_read(uint32_t ino, struct ext2_inode *in)
{
	if (ino == 0 || ino > sb.inodes_count)
		return -EIO;
	return bcache_io(inode_off(ino), in, sizeof(*in), false);
}

/* Only the first 128 bytes are ours; the rest of a large inode stays. */
static int inode_write(struct fs_node *n)
{
	return bcache_io(inode_off(n->ino), &n->in, sizeof(n->in), true);
}

static struct fs_node *node_get(uint32_t ino, int *err)
{
	struct fs_node *n;
	for (n = nodes; n; n = n->next) {
		if (n->ino == ino) {
			n->refs++;
			return n;
		}
	}
	if (!(n = calloc(1, sizeof(*n)))) {
		*err = -ENOMEM;
		return NULL;
	}
	if ((*err = inode_read(ino, &n->in)) < 0) {
		free(n);
		return NULL;
	}
	n->refs = 1;
	n->ino = ino;
	n->next = nodes;
	nodes = n;
	return n;
}

/* ------------------------------------------------------------ bitmaps */

static void group_changed(uint32_t g)
{
	gd_dirty[g] = true;
	sb_dirty = true;
}

/* Allocate a block, near 'goal' if possible. */
static int block_alloc(uint64_t goal, uint64_t *out)
{
	if (sb.free_blocks_lo == 0)
		return -ENOSPC;
	if (goal < sb.first_data_block || goal >= nblocks)
		goal = sb.first_data_block;
	uint32_t g0 = (goal - sb.first_data_block) / sb.blocks_per_group;

	for (uint32_t k = 0; k < ngroups; k++) {
		uint32_t g = (g0 + k) % ngroups;
		struct ext2_gd *gd = &gds[g];
		if (gd->free_blocks == 0)
			continue;
		uint64_t base = sb.first_data_block + (uint64_t)g * sb.blocks_per_group;
		uint32_t count = nblocks - base < sb.blocks_per_group ? nblocks - base
								     : sb.blocks_per_group;
		uint32_t start = k == 0 ? goal - base : 0;
		int err = -EIO;
		struct buf *b = bread(gd_block_bitmap(gd), &err);
		if (!b)
			return err;
		uint8_t *map = b->data;
		for (uint32_t j = 0; j < count; j++) {
			uint32_t bit = (start + j) % count;
			if (map[bit / 8] & (1u << (bit % 8)))
				continue;
			map[bit / 8] |= 1u << (bit % 8);
			bdirty(b);
			brelse(b);
			gd->free_blocks--;
			sb.free_blocks_lo--;
			group_changed(g);
			*out = base + bit;
			return 0;
		}
		brelse(b);
	}
	return -ENOSPC;
}

static int block_free(uint64_t blk)
{
	if (blk < sb.first_data_block || blk >= nblocks)
		return -EIO;
	uint32_t g = (blk - sb.first_data_block) / sb.blocks_per_group;
	uint32_t bit = (blk - sb.first_data_block) % sb.blocks_per_group;
	int err = -EIO;
	struct buf *b = bread(gd_block_bitmap(&gds[g]), &err);
	if (!b)
		return err;
	uint8_t *map = b->data;
	if (map[bit / 8] & (1u << (bit % 8))) {
		map[bit / 8] &= ~(1u << (bit % 8));
		bdirty(b);
		gds[g].free_blocks++;
		sb.free_blocks_lo++;
		group_changed(g);
	}
	brelse(b);
	return 0;
}

/*
 * Allocate an inode.  Files go near their directory; directories go to
 * the group with the most free inodes, spreading the tree out.
 */
static int inode_alloc(uint32_t dir_ino, bool is_dir, uint32_t *out)
{
	if (sb.free_inodes == 0)
		return -ENOSPC;
	uint32_t g0 = (dir_ino - 1) / sb.inodes_per_group;
	if (is_dir) {
		for (uint32_t g = 0; g < ngroups; g++)
			if (gds[g].free_inodes > gds[g0].free_inodes)
				g0 = g;
	}
	for (uint32_t k = 0; k < ngroups; k++) {
		uint32_t g = (g0 + k) % ngroups;
		if (gds[g].free_inodes == 0)
			continue;
		int err = -EIO;
		struct buf *b = bread(gd_inode_bitmap(&gds[g]), &err);
		if (!b)
			return err;
		uint8_t *map = b->data;
		for (uint32_t bit = 0; bit < sb.inodes_per_group; bit++) {
			uint32_t ino = g * sb.inodes_per_group + bit + 1;
			if (ino < sb.first_ino || (map[bit / 8] & (1u << (bit % 8))))
				continue;
			map[bit / 8] |= 1u << (bit % 8);
			bdirty(b);
			brelse(b);
			gds[g].free_inodes--;
			if (is_dir)
				gds[g].used_dirs++;
			sb.free_inodes--;
			group_changed(g);
			*out = ino;
			return 0;
		}
		brelse(b);
	}
	return -ENOSPC;
}

static int inode_free(uint32_t ino, bool is_dir)
{
	uint32_t g = (ino - 1) / sb.inodes_per_group, bit = (ino - 1) % sb.inodes_per_group;
	int err = -EIO;
	struct buf *b = bread(gd_inode_bitmap(&gds[g]), &err);
	if (!b)
		return err;
	uint8_t *map = b->data;
	if (map[bit / 8] & (1u << (bit % 8))) {
		map[bit / 8] &= ~(1u << (bit % 8));
		bdirty(b);
		gds[g].free_inodes++;
		if (is_dir && gds[g].used_dirs)
			gds[g].used_dirs--;
		sb.free_inodes++;
		group_changed(g);
	}
	brelse(b);
	return 0;
}

/* ------------------------------------------------------- block mapping */

/* Logical to physical through an extent tree (read only); 0 for a hole. */
static int extent_map(struct fs_node *n, uint64_t lblk, uint64_t *pblk)
{
	struct buf *b = NULL;
	const struct ext4_extent_header *h = (const void *)n->in.block;
	int err = -EIO;

	*pblk = 0;
	for (int level = 0;; level++) {
		if (h->magic != EXT4_EXT_MAGIC || level > 5)
			goto out;
		if (h->depth == 0) {
			const struct ext4_extent *e = (const void *)(h + 1);
			for (unsigned i = 0; i < h->entries; i++) {
				unsigned len = e[i].len > 32768 ? e[i].len - 32768 : e[i].len;
				if (lblk >= e[i].block && lblk < (uint64_t)e[i].block + len) {
					/* Uninitialized extents read as zeros: a hole. */
					if (e[i].len <= 32768)
						*pblk = ((uint64_t)e[i].start_hi << 32 | e[i].start_lo) +
							lblk - e[i].block;
					break;
				}
			}
			err = 0;
			goto out;
		}
		/* The last index entry starting at or before lblk. */
		const struct ext4_extent_idx *ix = (const void *)(h + 1);
		int k = -1;
		for (unsigned i = 0; i < h->entries && ix[i].block <= lblk; i++)
			k = i;
		if (k < 0) {
			err = 0;
			goto out;
		}
		uint64_t next = (uint64_t)ix[k].leaf_hi << 32 | ix[k].leaf_lo;
		if (b)
			brelse(b);
		if (!(b = bread(next, &err)))
			return err;
		h = b->data;
	}
out:
	if (b)
		brelse(b);
	return err;
}

/* A new block for the file: counted in i_blocks (512-byte units). */
static int file_block_alloc(struct fs_node *n, uint64_t goal, uint64_t *out)
{
	int r = block_alloc(goal ? goal : inode_off(n->ino) / bs, out);
	if (r == 0)
		n->in.blocks_lo += bs / 512;
	return r;
}

/*
 * The physical block of logical block 'lblk' (0: a hole).  With 'alloc'
 * missing blocks, indirect ones included, are allocated; *fresh then
 * says whether the data block is new (and so holds garbage).
 */
static int bmap(struct fs_node *n, uint64_t lblk, bool alloc, uint64_t *pblk, bool *fresh)
{
	uint64_t ptrs = bs / 4;
	int depth, r;
	uint32_t *slot;

	if (fresh)
		*fresh = false;
	if (n->in.flags & EXTENTS_FL)
		return alloc ? -EROFS : extent_map(n, lblk, pblk);

	/* Which tree, and the path through it. */
	uint64_t idx[3];
	if (lblk < NDIR_BLOCKS) {
		depth = 0;
		slot = &n->in.block[lblk];
	} else if ((lblk -= NDIR_BLOCKS) < ptrs) {
		depth = 1;
		slot = &n->in.block[IND_BLOCK];
		idx[0] = lblk;
	} else if ((lblk -= ptrs) < ptrs * ptrs) {
		depth = 2;
		slot = &n->in.block[DIND_BLOCK];
		idx[0] = lblk / ptrs;
		idx[1] = lblk % ptrs;
	} else if ((lblk -= ptrs * ptrs) < ptrs * ptrs * ptrs) {
		depth = 3;
		slot = &n->in.block[TIND_BLOCK];
		idx[0] = lblk / (ptrs * ptrs);
		idx[1] = lblk / ptrs % ptrs;
		idx[2] = lblk % ptrs;
	} else {
		return -EFBIG;
	}

	uint64_t blk = *slot, goal = 0;
	if (!blk) {
		if (!alloc) {
			*pblk = 0;
			return 0;
		}
		if ((r = file_block_alloc(n, 0, &blk)) < 0)
			return r;
		*slot = blk;
		if (depth > 0) {        /* a new indirect block: zeros */
			struct buf *z = bget(blk, &r);
			if (!z)
				return r;
			bdirty(z);
			brelse(z);
		} else if (fresh) {
			*fresh = true;
		}
	}
	for (int level = 0; level < depth; level++) {
		struct buf *b = bread(blk, &r);
		if (!b)
			return r;
		uint32_t *p = b->data;
		uint64_t next = p[idx[level]];
		if (!next) {
			if (!alloc) {
				brelse(b);
				*pblk = 0;
				return 0;
			}
			goal = blk + 1;
			if ((r = file_block_alloc(n, goal, &next)) < 0) {
				brelse(b);
				return r;
			}
			p[idx[level]] = next;
			bdirty(b);
			if (level + 1 < depth) {
				struct buf *z = bget(next, &r);
				if (!z) {
					brelse(b);
					return r;
				}
				bdirty(z);
				brelse(z);
			} else if (fresh) {
				*fresh = true;
			}
		}
		brelse(b);
		blk = next;
	}
	*pblk = blk;
	return 0;
}

/*
 * Free the blocks of an indirect tree of 'depth' levels under 'blk' that
 * map its logical blocks 'from' and up.  *all says whether 'blk' itself
 * went too.
 */
static int free_tree(struct fs_node *n, uint64_t blk, int depth, uint64_t from, bool *all)
{
	uint64_t ptrs = bs / 4, span = 1;
	int r;

	if (depth == 0) {
		*all = true;
		n->in.blocks_lo -= bs / 512;
		return block_free(blk);
	}
	for (int i = 1; i < depth; i++)
		span *= ptrs;
	struct buf *b = bread(blk, &r);
	if (!b)
		return r;
	uint32_t *p = b->data;
	bool empty = true;
	for (uint64_t i = 0; i < ptrs; i++) {
		if (!p[i])
			continue;
		if ((i + 1) * span <= from) {
			empty = false;          /* kept entirely */
			continue;
		}
		bool sub;
		if ((r = free_tree(n, p[i], depth - 1, from > i * span ? from - i * span : 0, &sub)) < 0) {
			brelse(b);
			return r;
		}
		if (sub) {
			p[i] = 0;
			bdirty(b);
		} else {
			empty = false;
		}
	}
	brelse(b);
	*all = empty;
	if (empty) {
		n->in.blocks_lo -= bs / 512;
		return block_free(blk);
	}
	return 0;
}

/* Free the file's blocks from logical block 'keep' on. */
static int free_blocks_from(struct fs_node *n, uint64_t keep)
{
	uint64_t ptrs = bs / 4, base = NDIR_BLOCKS, span = ptrs;
	int r;

	if (n->in.flags & EXTENTS_FL)
		return -EROFS;
	for (uint64_t i = keep; i < NDIR_BLOCKS; i++) {
		if (n->in.block[i]) {
			n->in.blocks_lo -= bs / 512;
			if ((r = block_free(n->in.block[i])) < 0)
				return r;
			n->in.block[i] = 0;
		}
	}
	for (int depth = 1; depth <= 3; depth++) {
		uint32_t *slot = &n->in.block[IND_BLOCK + depth - 1];
		if (*slot && keep < base + span) {
			bool all;
			if ((r = free_tree(n, *slot, depth, keep > base ? keep - base : 0, &all)) < 0)
				return r;
			if (all)
				*slot = 0;
		}
		base += span;
		span *= ptrs;
	}
	return 0;
}

/* ---------------------------------------------------------- file data */

/* Transfer file data in runs of contiguous blocks; holes read as zeros. */
static int file_io(struct fs_node *n, uint64_t off, char *buf, size_t len, bool write)
{
	static char zeros[65536];
	size_t done = 0;
	int r;

	while (done < len) {
		uint64_t lblk = (off + done) / bs, pblk;
		unsigned in = (off + done) % bs;
		size_t run = bs - in < len - done ? bs - in : len - done;
		bool fresh;

		if ((r = bmap(n, lblk, write, &pblk, &fresh)) < 0)
			return r;
		if (!pblk) {                    /* a hole (reading) */
			memset(buf + done, 0, run);
			done += run;
			continue;
		}
		/* A new block that is only partly written must not show garbage. */
		if (fresh && run < bs && (r = bdirect_io(pblk * bs, zeros, bs, true)) < 0)
			return r;
		for (uint64_t k = 1; done + run < len; k++) {
			uint64_t next;
			size_t more = bs < len - done - run ? bs : len - done - run;
			if ((r = bmap(n, lblk + k, write, &next, &fresh)) < 0)
				return r;
			if (next != pblk + k)
				break;
			if (fresh && more < bs && (r = bdirect_io(next * bs, zeros, bs, true)) < 0)
				return r;
			run += more;
		}
		if ((r = bdirect_io(pblk * bs + in, buf + done, run, write)) < 0)
			return r;
		done += run;
	}
	return 0;
}

/* -------------------------------------------------------- directories */

static unsigned dirent_size(unsigned name_len)
{
	return (8 + name_len + 3) & ~3u;
}

static uint8_t mode_to_ft(uint16_t mode)
{
	switch (mode & S_IFMT) {
	case S_IFREG: return FT_REG;
	case S_IFDIR: return FT_DIR;
	case S_IFCHR: return FT_CHR;
	case S_IFBLK: return FT_BLK;
	case S_IFIFO: return FT_FIFO;
	case S_IFLNK: return FT_SYMLINK;
	default:      return FT_UNKNOWN;
	}
}

/* Read the directory block holding byte 'pos'; NULL in *b for a hole. */
static int dir_block(struct fs_node *dir, uint64_t pos, struct buf **b)
{
	uint64_t pblk;
	int r = bmap(dir, pos / bs, false, &pblk, NULL);
	*b = NULL;
	if (r < 0 || !pblk)
		return r;
	*b = bread(pblk, &r);
	return *b ? 0 : r;
}

/* Is the entry at 'off' of a directory block sane? */
static bool dirent_ok(const struct ext2_dirent *d, unsigned off)
{
	return d->rec_len >= 8 && d->rec_len % 4 == 0 && off + d->rec_len <= bs &&
	       8u + d->name_len <= d->rec_len;
}

/* The next entry in use from byte *pos on: 1, 0 at the end, or -errno. */
static int dir_next(struct fs_node *dir, uint64_t *pos, struct entry *e)
{
	uint64_t size = isize(&dir->in);

	while (*pos < size) {
		struct buf *b;
		int r = dir_block(dir, *pos, &b);
		if (r < 0)
			return r;
		if (!b) {
			*pos = (*pos / bs + 1) * bs;
			continue;
		}
		unsigned off = *pos % bs;
		const struct ext2_dirent *d = (const void *)((char *)b->data + off);
		if (!dirent_ok(d, off)) {
			brelse(b);
			return -EIO;
		}
		*pos += d->rec_len;
		if (d->inode) {
			e->ino = d->inode;
			e->type = has_incompat(INCOMPAT_FILETYPE) ? d->file_type : FT_UNKNOWN;
			memcpy(e->name, d->name, d->name_len);
			e->name[d->name_len] = '\0';
			e->pos = *pos - d->rec_len;
			brelse(b);
			return 1;
		}
		brelse(b);
	}
	return 0;
}

static int dir_find(struct fs_node *dir, const char *name, size_t len, struct entry *e)
{
	uint64_t pos = 0;
	int r;
	if (!S_ISDIR(dir->in.mode))
		return -ENOTDIR;
	while ((r = dir_next(dir, &pos, e)) > 0)
		if (strlen(e->name) == len && memcmp(e->name, name, len) == 0)
			return 0;
	return r < 0 ? r : -ENOENT;
}

/* Changing a directory: a hashed (htree) index would go stale, so drop it. */
static void dir_touch(struct fs_node *dir)
{
	dir->in.flags &= ~INDEX_FL;
	dir->in.mtime = dir->in.ctime = now();
}

static int dir_add(struct fs_node *dir, const char *name, size_t len, uint32_t ino, uint8_t ft)
{
	unsigned need = dirent_size(len);
	uint64_t size = isize(&dir->in);
	int r;

	/* Room in an existing entry's slack, or in a free one. */
	for (uint64_t pos = 0; pos < size; pos += bs) {
		struct buf *b;
		if ((r = dir_block(dir, pos, &b)) < 0)
			return r;
		if (!b)
			continue;
		for (unsigned off = 0; off < bs;) {
			struct ext2_dirent *d = (void *)((char *)b->data + off);
			if (!dirent_ok(d, off)) {
				brelse(b);
				return -EIO;
			}
			unsigned used = d->inode ? dirent_size(d->name_len) : 0;
			if (d->rec_len - used >= need) {
				if (used) {
					unsigned rest = d->rec_len - used;
					d->rec_len = used;
					d = (void *)((char *)d + used);
					d->rec_len = rest;
				}
				d->inode = ino;
				d->name_len = len;
				d->file_type = has_incompat(INCOMPAT_FILETYPE) ? ft : 0;
				memcpy(d->name, name, len);
				bdirty(b);
				brelse(b);
				dir_touch(dir);
				return inode_write(dir);
			}
			off += d->rec_len;
		}
		brelse(b);
	}

	/* A new block at the end. */
	uint64_t pblk;
	if ((r = bmap(dir, size / bs, true, &pblk, NULL)) < 0)
		return r;
	struct buf *b = bget(pblk, &r);
	if (!b)
		return r;
	struct ext2_dirent *d = b->data;
	d->inode = ino;
	d->rec_len = bs;
	d->name_len = len;
	d->file_type = has_incompat(INCOMPAT_FILETYPE) ? ft : 0;
	memcpy(d->name, name, len);
	bdirty(b);
	brelse(b);
	set_isize(&dir->in, size + bs);
	dir_touch(dir);
	return inode_write(dir);
}

/* Remove the entry at byte 'pos', joining its space to the one before. */
static int dir_remove(struct fs_node *dir, uint64_t pos)
{
	struct buf *b;
	int r = dir_block(dir, pos, &b);
	if (r < 0 || !b)
		return r < 0 ? r : -EIO;
	unsigned target = pos % bs, off = 0, prev = 0;
	bool has_prev = false;
	while (off < target) {
		struct ext2_dirent *d = (void *)((char *)b->data + off);
		if (!dirent_ok(d, off))
			break;
		prev = off;
		has_prev = true;
		off += d->rec_len;
	}
	if (off != target) {
		brelse(b);
		return -EIO;
	}
	struct ext2_dirent *d = (void *)((char *)b->data + target);
	if (has_prev)
		((struct ext2_dirent *)((char *)b->data + prev))->rec_len += d->rec_len;
	else
		d->inode = 0;
	bdirty(b);
	brelse(b);
	dir_touch(dir);
	return inode_write(dir);
}

/* Point a directory's ".." at a new parent. */
static int dir_set_parent(struct fs_node *dir, uint32_t parent)
{
	uint64_t pos = 0;
	struct entry e;
	int r;
	while ((r = dir_next(dir, &pos, &e)) > 0) {
		if (strcmp(e.name, "..") == 0) {
			struct buf *b;
			if ((r = dir_block(dir, e.pos, &b)) < 0 || !b)
				return r < 0 ? r : -EIO;
			((struct ext2_dirent *)((char *)b->data + e.pos % bs))->inode = parent;
			bdirty(b);
			brelse(b);
			return 0;
		}
	}
	return r < 0 ? r : -EIO;
}

static int dir_empty(struct fs_node *dir)
{
	uint64_t pos = 0;
	struct entry e;
	int r;
	while ((r = dir_next(dir, &pos, &e)) > 0)
		if (strcmp(e.name, ".") != 0 && strcmp(e.name, "..") != 0)
			return 0;
	return r < 0 ? r : 1;
}

/* ------------------------------------------------------------- paths */

/* Find the inode of a path. */
static int resolve(const char *path, uint32_t *ino)
{
	uint32_t cur = ROOT_INO;
	struct entry e;
	int r;

	while (*path) {
		size_t len = strcspn(path, "/");
		if (len == 0) {
			path++;
			continue;
		}
		struct fs_node *dir = node_get(cur, &r);
		if (!dir)
			return r;
		r = dir_find(dir, path, len, &e);
		if (--dir->refs == 0) {         /* (a plain release: nothing to free) */
			for (struct fs_node **p = &nodes; *p; p = &(*p)->next)
				if (*p == dir) {
					*p = dir->next;
					break;
				}
			free(dir);
		}
		if (r < 0)
			return r;
		cur = e.ino;
		path += len;
	}
	*ino = cur;
	return 0;
}

/* The directory of a path (a node, to be put) and the last name in it. */
static int resolve_parent(const char *path, struct fs_node **dir, const char **name,
			  size_t *len)
{
	const char *slash = strrchr(path, '/');
	uint32_t ino = ROOT_INO;
	int r;

	*name = slash ? slash + 1 : path;
	*len = strlen(*name);
	if (*len == 0 || *len > 255)
		return *len ? -ENAMETOOLONG : -EINVAL;
	if (slash) {
		char *dpath = strndup(path, slash - path);
		if (!dpath)
			return -ENOMEM;
		r = resolve(dpath, &ino);
		free(dpath);
		if (r < 0)
			return r;
	}
	if (!(*dir = node_get(ino, &r)))
		return r;
	if (!S_ISDIR((*dir)->in.mode)) {
		(*dir)->refs--;
		return -ENOTDIR;
	}
	return 0;
}

/* ---------------------------------------------------------- operations */

static void e_put(struct fs_node *n);

static int e_lookup(const char *path, struct fs_node **np)
{
	uint32_t ino;
	int r = resolve(path, &ino);
	if (r < 0)
		return r;
	*np = node_get(ino, &r);
	return *np ? 0 : r;
}

/* Free an inode whose last link and last user are gone. */
static int inode_release(struct fs_node *n)
{
	int r = 0;
	bool is_dir = S_ISDIR(n->in.mode);
	bool fast_link = S_ISLNK(n->in.mode) && n->in.blocks_lo == 0;

	if (!fast_link && !(n->in.flags & EXTENTS_FL))
		r = free_blocks_from(n, 0);
	set_isize(&n->in, 0);
	n->in.dtime = now();
	if (r == 0 && (r = inode_write(n)) == 0)
		r = inode_free(n->ino, is_dir);
	return r;
}

static void e_put(struct fs_node *n)
{
	if (--n->refs > 0)
		return;
	for (struct fs_node **p = &nodes; *p; p = &(*p)->next) {
		if (*p == n) {
			*p = n->next;
			break;
		}
	}
	/* Unlinked while open: it goes now. */
	if (n->in.links_count == 0 && !readonly && inode_release(n) == 0)
		bflush();
	free(n);
}

static int e_stat(struct fs_node *n, struct stat *st)
{
	const struct ext2_inode *in = &n->in;
	uint64_t blocks = in->blocks_lo | (uint64_t)in->blocks_hi << 32;
	if (in->flags & HUGE_FILE_FL)
		blocks *= bs / 512;
	*st = (struct stat){
		.st_ino = n->ino,
		.st_mode = in->mode,
		.st_nlink = in->links_count,
		.st_uid = in->uid | (uint32_t)in->uid_hi << 16,
		.st_gid = in->gid | (uint32_t)in->gid_hi << 16,
		.st_size = S_ISREG(in->mode) || S_ISLNK(in->mode) ? isize(in) : in->size_lo,
		.st_blksize = bs,
		.st_blocks = blocks,
		.st_atime = in->atime,
		.st_mtime = in->mtime,
		.st_ctime = in->ctime,
	};
	return 0;
}

static ssize_t e_read(struct fs_node *n, off_t off, void *buf, size_t len)
{
	if (S_ISDIR(n->in.mode))
		return -EISDIR;
	uint64_t size = isize(&n->in);
	if (off < 0 || (uint64_t)off >= size)
		return 0;
	if (len > size - off)
		len = size - off;
	/* A short symbolic link lives in the block map itself. */
	if (S_ISLNK(n->in.mode) && n->in.blocks_lo == 0 && size < sizeof(n->in.block)) {
		memcpy(buf, (char *)n->in.block + off, len);
		return len;
	}
	int r = file_io(n, off, buf, len, false);
	return r < 0 ? r : (ssize_t)len;
}

static unsigned ft_to_dt(uint8_t ft)
{
	switch (ft) {
	case FT_REG:     return DT_REG;
	case FT_DIR:     return DT_DIR;
	case FT_CHR:     return DT_CHR;
	case FT_BLK:     return DT_BLK;
	case FT_FIFO:    return DT_FIFO;
	case FT_SYMLINK: return DT_LNK;
	default:         return DT_UNKNOWN;
	}
}

static int e_readdir(struct fs_node *n, uint64_t *cookie, struct fs_dirbuf *b)
{
	struct entry e;
	int r;

	if (!S_ISDIR(n->in.mode))
		return -ENOTDIR;
	uint64_t pos = *cookie;
	while ((r = dir_next(n, &pos, &e)) > 0) {
		if (strcmp(e.name, ".") == 0 || strcmp(e.name, "..") == 0)
			continue;
		uint8_t ft = e.type;
		if (ft == FT_UNKNOWN) {         /* old file systems: ask the inode */
			struct ext2_inode in;
			if (inode_read(e.ino, &in) == 0)
				ft = mode_to_ft(in.mode);
		}
		if (!fs_dirbuf_add(b, e.ino, ft_to_dt(ft), e.name, strlen(e.name))) {
			pos = e.pos;            /* resume here */
			break;
		}
	}
	*cookie = pos;
	return r < 0 ? r : 0;
}

static ssize_t e_write(struct fs_node *n, off_t off, const void *buf, size_t len)
{
	static const char zeros[4096];
	int r;

	if (S_ISDIR(n->in.mode))
		return -EISDIR;
	if (!S_ISREG(n->in.mode))
		return -EINVAL;
	uint64_t max = sb.feature_ro_compat & RO_COMPAT_LARGE_FILE ? 1ull << 40 : 0x7fffffff;
	if (off < 0 || (uint64_t)off + len > max)
		return -EFBIG;
	/* Writing past the end: the gap reads as zeros. */
	while (isize(&n->in) < (uint64_t)off) {
		uint64_t want = (uint64_t)off - isize(&n->in);
		size_t gap = want < sizeof(zeros) ? want : sizeof(zeros);
		if ((r = file_io(n, isize(&n->in), (char *)zeros, gap, true)) < 0)
			return r;
		set_isize(&n->in, isize(&n->in) + gap);
	}
	if (len && (r = file_io(n, off, (char *)buf, len, true)) < 0) {
		inode_write(n);                 /* keep the blocks it got */
		return r;
	}
	if ((uint64_t)off + len > isize(&n->in))
		set_isize(&n->in, off + len);
	n->in.mtime = n->in.ctime = now();
	if ((uint64_t)off + len > 0x7fffffff && !(sb.feature_ro_compat & RO_COMPAT_LARGE_FILE))
		return -EFBIG;
	return (r = inode_write(n)) < 0 ? r : (ssize_t)len;
}

static int e_truncate(struct fs_node *n, off_t len)
{
	int r;
	if (S_ISDIR(n->in.mode))
		return -EISDIR;
	if (len < 0)
		return -EINVAL;
	if ((uint64_t)len > isize(&n->in))
		return (r = e_write(n, len, NULL, 0)) < 0 ? r : 0;
	if ((r = free_blocks_from(n, (len + bs - 1) / bs)) < 0)
		return r;
	set_isize(&n->in, len);
	n->in.mtime = n->in.ctime = now();
	return inode_write(n);
}

/* Set an inode's owner; the high halves are where Linux keeps them. */
static void set_owner(struct ext2_inode *in, uid_t uid, gid_t gid)
{
	in->uid = uid;
	in->uid_hi = uid >> 16;
	in->gid = gid;
	in->gid_hi = gid >> 16;
}

/* Make a new inode and link it into a directory. */
static int make_node(const char *path, uint16_t mode, uid_t uid, gid_t gid,
		     struct fs_node **np)
{
	struct fs_node *dir, *n;
	const char *name;
	size_t len;
	uint32_t ino = 0;
	struct entry e;
	int r = resolve_parent(path, &dir, &name, &len);

	if (r < 0)
		return r;
	if ((r = dir_find(dir, name, len, &e)) != -ENOENT) {
		r = r == 0 ? -EEXIST : r;
		goto out;
	}
	if ((r = inode_alloc(dir->ino, S_ISDIR(mode), &ino)) < 0)
		goto out;
	if (!(n = calloc(1, sizeof(*n)))) {
		inode_free(ino, S_ISDIR(mode));
		r = -ENOMEM;
		goto out;
	}
	n->refs = 1;
	n->ino = ino;
	n->in.mode = mode;
	set_owner(&n->in, uid, gid);
	n->in.links_count = 1;
	n->in.atime = n->in.ctime = n->in.mtime = now();
	n->next = nodes;
	nodes = n;

	if (S_ISDIR(mode)) {
		/* "." and ".." in the first block; the parent gains a link. */
		uint64_t pblk;
		struct buf *b;
		if ((r = bmap(n, 0, true, &pblk, NULL)) < 0 || !(b = bget(pblk, &r)))
			goto undo;
		struct ext2_dirent *d = b->data;
		bool ft = has_incompat(INCOMPAT_FILETYPE);
		*d = (struct ext2_dirent){ ino, 12, 1, ft ? FT_DIR : 0 };
		memcpy(d->name, ".", 1);
		d = (void *)((char *)b->data + 12);
		*d = (struct ext2_dirent){ dir->ino, bs - 12, 2, ft ? FT_DIR : 0 };
		memcpy(d->name, "..", 2);
		bdirty(b);
		brelse(b);
		set_isize(&n->in, bs);
		n->in.links_count = 2;
		dir->in.links_count++;
	}
	if ((r = inode_write(n)) < 0 || (r = dir_add(dir, name, len, ino, mode_to_ft(mode))) < 0)
		goto undo;
	*np = n;
	goto out;
undo:
	if (S_ISDIR(mode))
		dir->in.links_count--;
	n->in.links_count = 0;
	e_put(n);                       /* frees what it got */
out:
	e_put(dir);
	return r;
}

static int e_create(const char *path, mode_t mode, uid_t uid, gid_t gid, struct fs_node **np)
{
	return make_node(path, S_IFREG | (mode & 07777), uid, gid, np);
}

static int e_mkdir(const char *path, mode_t mode, uid_t uid, gid_t gid)
{
	struct fs_node *n;
	int r = make_node(path, S_IFDIR | (mode & 07777), uid, gid, &n);
	if (r == 0)
		e_put(n);
	return r;
}

static int e_unlink(const char *path);

/*
 * A symbolic link.  A target shorter than the block map is kept in it
 * (a "fast" link, with no blocks), a longer one in a block.
 */
static int e_symlink(const char *path, const char *target, uid_t uid, gid_t gid)
{
	size_t len = strlen(target);
	struct fs_node *n;
	int r;

	if (len >= bs)
		return -ENAMETOOLONG;
	if ((r = make_node(path, S_IFLNK | 0777, uid, gid, &n)) < 0)
		return r;
	if (len < sizeof(n->in.block))
		memcpy(n->in.block, target, len);
	else
		r = file_io(n, 0, (char *)target, len, true);
	set_isize(&n->in, len);
	if (r == 0)
		r = inode_write(n);
	e_put(n);
	if (r < 0)
		e_unlink(path);
	return r;
}

/* Another name for a node (not a directory: libfs checks). */
static int e_link(const char *from, const char *to)
{
	struct fs_node *dir, *n;
	const char *name;
	size_t len;
	struct entry e;
	uint32_t ino;
	int r = resolve(from, &ino);

	if (r < 0 || !(n = node_get(ino, &r)))
		return r;
	if (n->in.links_count >= 65000)
		r = -EMLINK;
	else if ((r = resolve_parent(to, &dir, &name, &len)) == 0) {
		if ((r = dir_find(dir, name, len, &e)) != -ENOENT)
			r = r == 0 ? -EEXIST : r;
		else if ((r = dir_add(dir, name, len, ino, mode_to_ft(n->in.mode))) >= 0) {
			n->in.links_count++;
			n->in.ctime = now();
			r = inode_write(n);
		}
		e_put(dir);
	}
	e_put(n);
	return r;
}

/* Drop one link of an inode (its entry already removed). */
static int unlink_inode(struct fs_node *n)
{
	if (n->in.links_count > 0)
		n->in.links_count--;
	n->in.ctime = now();
	/* A directory's "." is a link too. */
	if (S_ISDIR(n->in.mode) && n->in.links_count == 1)
		n->in.links_count = 0;
	return inode_write(n);         /* freed when its last user puts it */
}

static int remove_path(const char *path, bool want_dir)
{
	struct fs_node *dir, *n = NULL;
	const char *name;
	size_t len;
	struct entry e;
	int r = resolve_parent(path, &dir, &name, &len);

	if (r < 0)
		return r;
	if ((r = dir_find(dir, name, len, &e)) < 0 || !(n = node_get(e.ino, &r)))
		goto out;
	if (want_dir && !S_ISDIR(n->in.mode))
		r = -ENOTDIR;
	else if (!want_dir && S_ISDIR(n->in.mode))
		r = -EISDIR;
	else if (want_dir && (r = dir_empty(n)) >= 0)
		r = r ? 0 : -ENOTEMPTY;
	if (r < 0)
		goto out;
	if ((r = dir_remove(dir, e.pos)) < 0 || (r = unlink_inode(n)) < 0)
		goto out;
	if (want_dir) {
		dir->in.links_count--;      /* its ".." */
		r = inode_write(dir);
	}
out:
	if (n)
		e_put(n);
	e_put(dir);
	return r;
}

static int e_unlink(const char *path)
{
	return remove_path(path, false);
}

static int e_rmdir(const char *path)
{
	if (strspn(path, "/") == strlen(path))
		return -EBUSY;
	return remove_path(path, true);
}

static int e_rename(const char *from, const char *to)
{
	struct fs_node *sdir = NULL, *ddir = NULL, *n = NULL, *victim = NULL;
	const char *sname, *dname;
	size_t slen, dlen, flen = strlen(from);
	struct entry se, de;
	int r;

	if (strncmp(to, from, flen) == 0 && to[flen] == '/')
		return -EINVAL;                 /* a directory into itself */
	if ((r = resolve_parent(from, &sdir, &sname, &slen)) < 0)
		return r;
	if ((r = resolve_parent(to, &ddir, &dname, &dlen)) < 0)
		goto out;
	if ((r = dir_find(sdir, sname, slen, &se)) < 0 || !(n = node_get(se.ino, &r)))
		goto out;
	bool is_dir = S_ISDIR(n->in.mode);

	/* Replace what is there. */
	r = dir_find(ddir, dname, dlen, &de);
	if (r == 0) {
		if (de.ino == se.ino) {
			r = 0;                  /* the same file */
			goto out;
		}
		if (!(victim = node_get(de.ino, &r)))
			goto out;
		if (S_ISDIR(victim->in.mode) != is_dir) {
			r = is_dir ? -ENOTDIR : -EISDIR;
			goto out;
		}
		if (is_dir && (r = dir_empty(victim)) <= 0) {
			r = r < 0 ? r : -ENOTEMPTY;
			goto out;
		}
		if ((r = dir_remove(ddir, de.pos)) < 0 || (r = unlink_inode(victim)) < 0)
			goto out;
		if (is_dir)
			ddir->in.links_count--;
	} else if (r != -ENOENT) {
		goto out;
	}

	/* Link the new name first, then drop the old one. */
	if ((r = dir_add(ddir, dname, dlen, n->ino, mode_to_ft(n->in.mode))) < 0)
		goto out;
	/* (In the same directory the old entry may have moved: find it again.) */
	if ((r = dir_find(sdir, sname, slen, &se)) < 0 || (r = dir_remove(sdir, se.pos)) < 0)
		goto out;
	if (is_dir && sdir->ino != ddir->ino) {
		if ((r = dir_set_parent(n, ddir->ino)) < 0)
			goto out;
		sdir->in.links_count--;
		ddir->in.links_count++;
		if ((r = inode_write(sdir)) < 0)
			goto out;
	}
	n->in.ctime = now();
	if ((r = inode_write(n)) == 0)
		r = inode_write(ddir);
out:
	if (victim)
		e_put(victim);
	if (n)
		e_put(n);
	if (ddir)
		e_put(ddir);
	e_put(sdir);
	return r;
}

/* ------------------------------------------------- superblock, groups */

static int write_super(void)
{
	sb.wtime = now();
	return bcache_io(1024, &sb, sizeof(sb), true);
}

static int e_sync(void)
{
	uint64_t gdt = (uint64_t)(sb.first_data_block + 1) * bs;
	int r;
	for (uint32_t g = 0; g < ngroups; g++) {
		if (gd_dirty[g]) {
			if ((r = bcache_io(gdt + (uint64_t)g * desc_size, &gds[g], desc_size, true)) < 0)
				return r;
			gd_dirty[g] = false;
		}
	}
	if (sb_dirty) {
		if ((r = write_super()) < 0)
			return r;
		sb_dirty = false;
	}
	return bflush();
}

/* Mark the file system cleanly unmounted. */
static int e_unmount(void)
{
	sb.state |= STATE_VALID;
	sb_dirty = true;
	return 0;
}

static int mount_fs(bool *ro)
{
	uint8_t raw[1024];
	int r;

	/* The superblock is at byte 1024, whatever the sector size. */
	if (dev.sector_size > 1024 || 2048 % dev.sector_size)
		return -EINVAL;
	if ((r = bdev_read(&dev, 1024 / dev.sector_size, 1024 / dev.sector_size, raw)) < 0)
		return r;
	memcpy(&sb, raw, sizeof(sb));
	if (sb.magic != EXT2_MAGIC || sb.log_block_size > 6 || sb.blocks_per_group == 0 ||
	    sb.inodes_per_group == 0 || sb.blocks_per_group > 8u * (1024u << sb.log_block_size))
		return -EINVAL;
	if (sb.rev_level == 0) {
		sb.first_ino = 11;
		sb.inode_size = 128;
		sb.feature_compat = sb.feature_incompat = sb.feature_ro_compat = 0;
	}

	if (sb.feature_incompat & ~INCOMPAT_READ) {
		fprintf(stderr, "ext2fs: unsupported features (incompat %#x)\n",
			sb.feature_incompat & ~INCOMPAT_READ);
		return -ENOTSUP;
	}
	if ((sb.feature_incompat & ~INCOMPAT_WRITE) || (sb.feature_ro_compat & ~RO_COMPAT_WRITE)) {
		if (!*ro)
			fprintf(stderr, "ext2fs: features this driver cannot write: read-only\n");
		*ro = true;
	}

	bs = 1024u << sb.log_block_size;
	inode_size = sb.inode_size;
	desc_size = has_incompat(INCOMPAT_64BIT) && sb.desc_size >= 64 ? 64 : 32;
	nblocks = sb.blocks_count_lo |
		  (has_incompat(INCOMPAT_64BIT) ? (uint64_t)sb.blocks_count_hi << 32 : 0);
	if (inode_size < 128 || inode_size > bs || (inode_size & (inode_size - 1)) ||
	    bs % dev.sector_size || nblocks * (bs / dev.sector_size) > dev.sectors ||
	    sb.first_data_block >= nblocks)
		return -EINVAL;
	ngroups = (nblocks - sb.first_data_block + sb.blocks_per_group - 1) / sb.blocks_per_group;
	if ((uint64_t)ngroups * sb.inodes_per_group < sb.inodes_count)
		return -EINVAL;

	if ((r = bcache_init(&dev, bs, 1024)) < 0)
		return r;
	gds = calloc(ngroups, sizeof(*gds));
	gd_dirty = calloc(ngroups, sizeof(*gd_dirty));
	if (!gds || !gd_dirty)
		return -ENOMEM;
	uint64_t gdt = (uint64_t)(sb.first_data_block + 1) * bs;
	for (uint32_t g = 0; g < ngroups; g++)
		if ((r = bcache_io(gdt + (uint64_t)g * desc_size, &gds[g], desc_size, false)) < 0)
			return r;

	if (!*ro) {
		/* Not clean while mounted; e_unmount sets it again. */
		if (!(sb.state & STATE_VALID))
			fprintf(stderr, "ext2fs: not cleanly unmounted; run fsck some time\n");
		sb.state &= ~STATE_VALID;
		sb.mtime = now();
		sb.mnt_count++;
		if ((r = write_super()) < 0 || (r = bflush()) < 0)
			return r;
	}
	return 0;
}

static int e_chmod(struct fs_node *n, mode_t mode)
{
	n->in.mode = (n->in.mode & S_IFMT) | mode;
	n->in.ctime = now();
	return inode_write(n);
}

static int e_chown(struct fs_node *n, uid_t uid, gid_t gid)
{
	set_owner(&n->in, uid, gid);
	n->in.ctime = now();
	return inode_write(n);
}

static int e_statfs(struct statvfs *sv)
{
	bool is64 = has_incompat(INCOMPAT_64BIT);
	uint64_t free = sb.free_blocks_lo | (is64 ? (uint64_t)sb.free_blocks_hi << 32 : 0);
	uint64_t reserved = sb.r_blocks_count_lo | (is64 ? (uint64_t)sb.r_blocks_count_hi << 32 : 0);

	sv->f_bsize = sv->f_frsize = bs;
	sv->f_blocks = nblocks;
	sv->f_bfree = free;
	sv->f_bavail = free > reserved ? free - reserved : 0;
	sv->f_files = sb.inodes_count;
	sv->f_ffree = sv->f_favail = sb.free_inodes;
	return 0;
}

static struct fs_ops ext2fs_ops = {
	.lookup = e_lookup, .put = e_put, .stat = e_stat, .read = e_read,
	.readdir = e_readdir, .write = e_write, .truncate = e_truncate,
	.create = e_create, .mkdir = e_mkdir, .unlink = e_unlink, .rmdir = e_rmdir,
	.rename = e_rename, .symlink = e_symlink, .link = e_link, .statfs = e_statfs, .chmod = e_chmod, .chown = e_chown, .sync = e_sync,
	.unmount = e_unmount,
};

int main(int argc, char **argv)
{
	readonly = argc > 2 && strcmp(argv[1], "-r") == 0;
	const char *device = argc > 1 ? argv[readonly ? 2 : 1] : NULL;
	int r;

	if (!device) {
		fprintf(stderr, "usage: ext2fs [-r] device\n");
		return 2;
	}
	if ((r = bdev_open(&dev, device)) < 0 || (r = mount_fs(&readonly)) < 0) {
		fprintf(stderr, "ext2fs: %s: %s\n", device,
			r == -EINVAL ? "not an ext2 file system" : strerror(-r));
		return 1;
	}
	if (readonly) {
		dev.readonly = true;
		ext2fs_ops.write = NULL;
		ext2fs_ops.truncate = NULL;
		ext2fs_ops.create = NULL;
		ext2fs_ops.mkdir = NULL;
		ext2fs_ops.unlink = NULL;
		ext2fs_ops.rmdir = NULL;
		ext2fs_ops.rename = NULL;
		ext2fs_ops.chmod = NULL;
		ext2fs_ops.chown = NULL;
		ext2fs_ops.sync = NULL;
		ext2fs_ops.unmount = NULL;
	}
	fs_serve(&ext2fs_ops);
}
