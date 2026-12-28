/*
 * The superblock and the block groups: descriptors, bitmaps, allocation.
 *
 * With group checksums (metadata_csum or uninit_bg) mke2fs leaves the
 * bitmaps of unused groups unwritten and flags them BLOCK_UNINIT or
 * INODE_UNINIT; such a bitmap is made up when first needed, as Linux
 * makes it: the group's own metadata in use, the rest free.  The inodes
 * of a group past ipg - itable_unused were never used (nor perhaps
 * zeroed), which is fine: a new inode is written whole.
 *
 * Bitmaps and descriptors change in the cache and in gds[]; their
 * checksums are brought up to date when they are written back, at each
 * commit (groups_write).
 *
 * A block freed is only marked free at the next commit.  File data goes
 * to the disk directly, ahead of the commit that records its blocks, so
 * a block given to another file before the freeing is committed could
 * have that file's data written into it while, should the system stop
 * before the commit, the old file still has it.  So until then nothing
 * else may have it: block_free notes it, and groups_write frees it.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ext2fs.h"

static bool *gd_dirty, *bbm_dirty, *ibm_dirty;  /* descriptor, block and inode bitmap */

static struct run { uint64_t start, count; } *freed;    /* since the last commit */
static size_t nfreed, freed_cap;
static uint64_t freed_blocks;

uint64_t gd_block_bitmap(const struct ext2_gd *g)
{
	return g->block_bitmap | (desc_size >= 64 ? (uint64_t)g->block_bitmap_hi << 32 : 0);
}

uint64_t gd_inode_bitmap(const struct ext2_gd *g)
{
	return g->inode_bitmap | (desc_size >= 64 ? (uint64_t)g->inode_bitmap_hi << 32 : 0);
}

uint64_t gd_inode_table(const struct ext2_gd *g)
{
	return g->inode_table | (desc_size >= 64 ? (uint64_t)g->inode_table_hi << 32 : 0);
}

/* A count split over the two halves of a descriptor. */
static uint32_t get2(uint16_t lo, uint16_t hi)
{
	return lo | (desc_size >= 64 ? (uint32_t)hi << 16 : 0);
}

static void set2(uint16_t *lo, uint16_t *hi, uint32_t v)
{
	*lo = v;
	if (desc_size >= 64)
		*hi = v >> 16;
}

#define GD_GET(g, f)    get2(gds[g].f, gds[g].f##_hi)
#define GD_ADD(g, f, d) set2(&gds[g].f, &gds[g].f##_hi, GD_GET(g, f) + (d))

uint64_t free_blocks_count(void)
{
	return sb.free_blocks_lo |
	       (has_incompat(INCOMPAT_64BIT) ? (uint64_t)sb.free_blocks_hi << 32 : 0);
}

static void free_blocks_add(int64_t d)
{
	uint64_t v = free_blocks_count() + d;
	sb.free_blocks_lo = v;
	if (has_incompat(INCOMPAT_64BIT))
		sb.free_blocks_hi = v >> 32;
}

static uint64_t group_first(uint32_t g)
{
	return sb.first_data_block + (uint64_t)g * sb.blocks_per_group;
}

static uint32_t group_blocks(uint32_t g)
{
	uint64_t first = group_first(g);
	return nblocks - first < sb.blocks_per_group ? nblocks - first : sb.blocks_per_group;
}

static bool power_of(uint32_t g, uint32_t base)
{
	for (uint64_t p = 1; p <= g; p *= base)
		if (p == g)
			return true;
	return false;
}

/* Does group g hold a copy of the superblock (and descriptor table)? */
static bool has_super(uint32_t g)
{
	if (g == 0)
		return true;
	if (has_compat(COMPAT_SPARSE_SUPER2))
		return g == sb.backup_bgs[0] || g == sb.backup_bgs[1];
	if (!has_ro_compat(RO_COMPAT_SPARSE_SUPER))
		return true;
	return power_of(g, 3) || power_of(g, 5) || power_of(g, 7);
}

static void set_bit(uint8_t *map, uint32_t bit)
{
	map[bit / 8] |= 1u << (bit % 8);
}

static void group_changed(uint32_t g)
{
	gd_dirty[g] = true;
	sb_dirty = true;
}

/* The block bitmap of a group that never had one written. */
static void init_block_bitmap(uint32_t g, uint8_t *map)
{
	uint64_t first = group_first(g);
	uint32_t count = group_blocks(g);
	uint32_t gdt = (ngroups * desc_size + bs - 1) / bs;
	uint32_t itable = (sb.inodes_per_group * inode_size + bs - 1) / bs;
	const struct ext2_gd *gd = &gds[g];

	memset(map, 0, bs);
	if (has_super(g))
		for (uint32_t i = 0; i < 1 + gdt + sb.reserved_gdt_blocks; i++)
			set_bit(map, i);
	/* Its own bitmaps and inode table, if they are in it (not with flex_bg). */
	uint64_t own[2] = { gd_block_bitmap(gd), gd_inode_bitmap(gd) };
	for (int i = 0; i < 2; i++)
		if (own[i] >= first && own[i] < first + count)
			set_bit(map, own[i] - first);
	for (uint32_t i = 0; i < itable; i++) {
		uint64_t b = gd_inode_table(gd) + i;
		if (b >= first && b < first + count)
			set_bit(map, b - first);
	}
	for (uint32_t bit = count; bit < bs * 8; bit++)
		set_bit(map, bit);              /* past the group's end */
}

static struct buf *block_bitmap(uint32_t g, int *err)
{
	struct ext2_gd *gd = &gds[g];
	if (!group_csum || !(gd->flags & BG_BLOCK_UNINIT))
		return bread(gd_block_bitmap(gd), err);
	struct buf *b = bget(gd_block_bitmap(gd), err);
	if (b) {
		init_block_bitmap(g, b->data);
		bdirty(b);
		gd->flags &= ~BG_BLOCK_UNINIT;
		bbm_dirty[g] = true;
		group_changed(g);
	}
	return b;
}

static struct buf *inode_bitmap(uint32_t g, int *err)
{
	struct ext2_gd *gd = &gds[g];
	if (!group_csum || !(gd->flags & BG_INODE_UNINIT))
		return bread(gd_inode_bitmap(gd), err);
	struct buf *b = bget(gd_inode_bitmap(gd), err);
	if (b) {
		for (uint32_t bit = sb.inodes_per_group; bit < bs * 8; bit++)
			set_bit(b->data, bit);
		bdirty(b);
		gd->flags &= ~BG_INODE_UNINIT;
		ibm_dirty[g] = true;
		group_changed(g);
	}
	return b;
}

/* Allocate a block, near 'goal' if possible. */
int block_alloc(uint64_t goal, uint64_t *out)
{
	if (free_blocks_count() == 0)
		return -ENOSPC;
	if (goal < sb.first_data_block || goal >= nblocks)
		goal = sb.first_data_block;
	uint32_t g0 = (goal - sb.first_data_block) / sb.blocks_per_group;

	for (uint32_t k = 0; k < ngroups; k++) {
		uint32_t g = (g0 + k) % ngroups;
		if (GD_GET(g, free_blocks) == 0)
			continue;
		uint64_t base = group_first(g);
		uint32_t count = group_blocks(g);
		uint32_t start = k == 0 ? goal - base : 0;
		int err = -EIO;
		struct buf *b = block_bitmap(g, &err);
		if (!b)
			return err;
		uint8_t *map = b->data;
		for (uint32_t j = 0; j < count; j++) {
			uint32_t bit = (start + j) % count;
			if (map[bit / 8] & (1u << (bit % 8)))
				continue;
			set_bit(map, bit);
			bdirty(b);
			brelse(b);
			GD_ADD(g, free_blocks, -1);
			free_blocks_add(-1);
			bbm_dirty[g] = true;
			group_changed(g);
			*out = base + bit;
			return 0;
		}
		brelse(b);
	}
	return -ENOSPC;
}

/* Note a block freed (see the top), a run at a time. */
int block_free(uint64_t blk)
{
	if (blk < sb.first_data_block || blk >= nblocks)
		return damaged("freeing block %llu, outside the file system",
			       (unsigned long long)blk);
	struct run *last = nfreed ? &freed[nfreed - 1] : NULL;
	if (last && blk == last->start + last->count) {
		last->count++;
	} else {
		if (nfreed == freed_cap) {
			size_t cap = freed_cap ? 2 * freed_cap : 64;
			struct run *f = realloc(freed, cap * sizeof(*f));
			if (!f)
				return -ENOMEM;
			freed = f;
			freed_cap = cap;
		}
		freed[nfreed++] = (struct run){ blk, 1 };
	}
	freed_blocks++;
	/*
	 * Forget what the cache holds of it: a dirty copy (of a map block,
	 * say) written later would land on whatever the block holds by then.
	 */
	binval(blk, 1);
	return 0;
}

/* Blocks freed and not yet committed: to be counted as free. */
uint64_t blocks_freed(void)
{
	return freed_blocks;
}

/* Mark a block free in its bitmap. */
static int block_release(uint64_t blk)
{
	uint32_t g = (blk - sb.first_data_block) / sb.blocks_per_group;
	uint32_t bit = (blk - sb.first_data_block) % sb.blocks_per_group;
	int err = -EIO;
	struct buf *b = block_bitmap(g, &err);
	if (!b)
		return err;
	uint8_t *map = b->data;
	if (map[bit / 8] & (1u << (bit % 8))) {
		map[bit / 8] &= ~(1u << (bit % 8));
		bdirty(b);
		GD_ADD(g, free_blocks, 1);
		free_blocks_add(1);
		bbm_dirty[g] = true;
		group_changed(g);
	} else {
		/* (Noted; the commit goes on.) */
		damaged("block %llu freed, but it was free", (unsigned long long)blk);
	}
	brelse(b);
	return 0;
}

/*
 * Allocate an inode.  Files go near their directory; directories go to
 * the group with the most free inodes, spreading the tree out.
 */
int inode_alloc(uint32_t dir_ino, bool is_dir, uint32_t *out)
{
	if (sb.free_inodes == 0)
		return -ENOSPC;
	uint32_t g0 = (dir_ino - 1) / sb.inodes_per_group;
	if (is_dir) {
		for (uint32_t g = 0; g < ngroups; g++)
			if (GD_GET(g, free_inodes) > GD_GET(g0, free_inodes))
				g0 = g;
	}
	for (uint32_t k = 0; k < ngroups; k++) {
		uint32_t g = (g0 + k) % ngroups;
		if (GD_GET(g, free_inodes) == 0)
			continue;
		int err = -EIO;
		struct buf *b = inode_bitmap(g, &err);
		if (!b)
			return err;
		uint8_t *map = b->data;
		for (uint32_t bit = 0; bit < sb.inodes_per_group; bit++) {
			uint32_t ino = g * sb.inodes_per_group + bit + 1;
			if (ino < sb.first_ino || (map[bit / 8] & (1u << (bit % 8))))
				continue;
			set_bit(map, bit);
			bdirty(b);
			brelse(b);
			GD_ADD(g, free_inodes, -1);
			if (is_dir)
				GD_ADD(g, used_dirs, 1);
			/* Now in use: the never-used part of the table starts after it. */
			if (group_csum && bit >= sb.inodes_per_group - GD_GET(g, itable_unused))
				set2(&gds[g].itable_unused, &gds[g].itable_unused_hi,
				     sb.inodes_per_group - bit - 1);
			sb.free_inodes--;
			ibm_dirty[g] = true;
			group_changed(g);
			*out = ino;
			return 0;
		}
		brelse(b);
	}
	return -ENOSPC;
}

int inode_free(uint32_t ino, bool is_dir)
{
	uint32_t g = (ino - 1) / sb.inodes_per_group, bit = (ino - 1) % sb.inodes_per_group;
	int err = -EIO;
	struct buf *b = inode_bitmap(g, &err);
	if (!b)
		return err;
	uint8_t *map = b->data;
	if (map[bit / 8] & (1u << (bit % 8))) {
		map[bit / 8] &= ~(1u << (bit % 8));
		bdirty(b);
		GD_ADD(g, free_inodes, 1);
		if (is_dir && GD_GET(g, used_dirs))
			GD_ADD(g, used_dirs, -1);
		sb.free_inodes++;
		ibm_dirty[g] = true;
		group_changed(g);
	} else {
		damaged("inode %u freed, but it was free", ino);
	}
	brelse(b);
	return 0;
}

static uint64_t gdt_off(void)
{
	return (uint64_t)(sb.first_data_block + 1) * bs;
}

int groups_load(void)
{
	free(gds);
	free(gd_dirty);
	gds = calloc(ngroups, sizeof(*gds));
	gd_dirty = calloc(3 * (size_t)ngroups, sizeof(bool));
	if (!gds || !gd_dirty)
		return -ENOMEM;
	bbm_dirty = gd_dirty + ngroups;
	ibm_dirty = bbm_dirty + ngroups;
	for (uint32_t g = 0; g < ngroups; g++) {
		int r = bcache_io(gdt_off() + (uint64_t)g * desc_size, &gds[g], desc_size, false);
		if (r < 0)
			return r;
		if (group_csum && gds[g].checksum != gd_csum(g, &gds[g])) {
			fprintf(stderr, "ext2fs: group %u: bad descriptor checksum\n", g);
			return -EIO;
		}
	}
	return 0;
}

int super_write(void)
{
	sb.wtime = now();
	if (metadata_csum)
		sb.checksum = super_csum(&sb);
	return bcache_io(1024, &sb, sizeof(sb), true);
}

/*
 * For a commit: free the blocks freed since the last, bring the bitmaps'
 * and descriptors' checksums up to date, and write them.
 */
int groups_write(void)
{
	int r;
	for (; nfreed > 0; nfreed--) {
		struct run *f = &freed[nfreed - 1];
		for (; f->count > 0; f->count--, freed_blocks--)
			if ((r = block_release(f->start + f->count - 1)) < 0)
				return r;
	}
	for (uint32_t g = 0; g < ngroups; g++) {
		struct ext2_gd *gd = &gds[g];
		struct buf *b;
		if (bbm_dirty[g] && metadata_csum) {
			if (!(b = bread(gd_block_bitmap(gd), &r)))
				return r;
			uint32_t c = crc32c(csum_seed, b->data, sb.clusters_per_group / 8);
			brelse(b);
			gd->block_bitmap_csum = c;
			if (desc_size >= 64)
				gd->block_bitmap_csum_hi = c >> 16;
		}
		if (ibm_dirty[g] && metadata_csum) {
			if (!(b = bread(gd_inode_bitmap(gd), &r)))
				return r;
			uint32_t c = crc32c(csum_seed, b->data, sb.inodes_per_group / 8);
			brelse(b);
			gd->inode_bitmap_csum = c;
			if (desc_size >= 64)
				gd->inode_bitmap_csum_hi = c >> 16;
		}
		if (gd_dirty[g] || bbm_dirty[g] || ibm_dirty[g]) {
			if (group_csum)
				gd->checksum = gd_csum(g, gd);
			if ((r = bcache_io(gdt_off() + (uint64_t)g * desc_size, gd, desc_size, true)) < 0)
				return r;
			gd_dirty[g] = bbm_dirty[g] = ibm_dirty[g] = false;
		}
	}
	if (sb_dirty) {
		if ((r = super_write()) < 0)
			return r;
		sb_dirty = false;
	}
	return 0;
}
