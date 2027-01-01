/*
 * Inodes, their maps of blocks, and file data.
 *
 * A file's blocks are mapped by 12 direct block numbers, then a single,
 * a double and a triple indirect block (ext2, ext3), or by a tree of
 * extents (ext4: extent.c).  Inodes are read and written whole, so that
 * the large part of a large inode (extra times, the high half of the
 * checksum) is kept, and the checksum covers it.
 */
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include "ext2fs.h"

/*
 * The inodes in use, each with a count of its users, in a hash table by
 * number.  One whose last user goes is kept, unused, on the idle list
 * (the least recently used first), so that a path looked up again does
 * not read and check its directories' inodes again; past IDLE_MAX the
 * oldest goes.  A node is the inode: every change is made to it, and
 * written from it, so one kept is never stale.  An inode with no links
 * left is not kept: its last user frees it (e_put).  Lookups may run in
 * several threads at once (<inix/fs.h>), so the table, the idle list and
 * the counts are under nodes_lock; a node's inode is only changed by
 * requests that run alone.
 */
#define NODE_BUCKETS    1024            /* (a power of two) */
#define IDLE_MAX        1024

static struct fs_node *buckets[NODE_BUCKETS];
static struct fs_node *idle_first, *idle_last;
static unsigned nidle;
static pthread_mutex_t nodes_lock = PTHREAD_MUTEX_INITIALIZER;

uint64_t isize(const struct ext2_inode *in)
{
	return in->size_lo | (uint64_t)in->size_hi << 32;
}

void set_isize(struct ext2_inode *in, uint64_t size)
{
	in->size_lo = size;
	in->size_hi = size >> 32;
}

uint64_t inode_off(uint32_t ino)
{
	uint32_t g = (ino - 1) / sb.inodes_per_group, i = (ino - 1) % sb.inodes_per_group;
	return gd_inode_table(&gds[g]) * bs + (uint64_t)i * inode_size;
}

/* The first 128 bytes, unchecked: enough to know what a file is. */
int inode_read(uint32_t ino, struct ext2_inode *in)
{
	if (ino == 0 || ino > sb.inodes_count)
		return damaged("an entry names inode %u, past the last", ino);
	return bcache_io(inode_off(ino), in, sizeof(*in), false);
}

int inode_write(struct fs_node *n)
{
	inode_csum_set(n->ino, &n->in);
	return bcache_io(inode_off(n->ino), &n->in, inode_size, true);
}

static struct fs_node *node_alloc(uint32_t ino)
{
	struct fs_node *n = calloc(1, sizeof(*n) + inode_size - 128);
	if (n) {
		n->refs = 1;
		n->ino = ino;
	}
	return n;
}

static struct fs_node **bucket(uint32_t ino)
{
	return &buckets[ino & (NODE_BUCKETS - 1)];
}

static void node_list(struct fs_node *n)
{
	struct fs_node **b = bucket(n->ino);
	n->next = *b;
	*b = n;
}

static void idle_remove(struct fs_node *n)
{
	*(n->idle_prev ? &n->idle_prev->idle_next : &idle_first) = n->idle_next;
	*(n->idle_next ? &n->idle_next->idle_prev : &idle_last) = n->idle_prev;
	n->idle_prev = n->idle_next = NULL;
	nidle--;
}

/* A node for a new inode: zeroed, and in use. */
struct fs_node *node_new(uint32_t ino)
{
	struct fs_node *n = node_alloc(ino);
	if (n) {
		pthread_mutex_lock(&nodes_lock);
		node_list(n);
		pthread_mutex_unlock(&nodes_lock);
	}
	return n;
}

static void unlist_locked(struct fs_node *n)
{
	if (n == idle_first || n->idle_prev)    /* (on the idle list) */
		idle_remove(n);
	for (struct fs_node **p = bucket(n->ino); *p; p = &(*p)->next) {
		if (*p == n) {
			*p = n->next;
			return;
		}
	}
}

/* An unused node kept, the most recently used; the oldest goes if too many are. */
static void idle_add(struct fs_node *n)
{
	n->idle_prev = idle_last;
	n->idle_next = NULL;
	*(idle_last ? &idle_last->idle_next : &idle_first) = n;
	idle_last = n;
	if (++nidle > IDLE_MAX) {
		struct fs_node *old = idle_first;
		unlist_locked(old);
		free(old);
	}
}

void node_unlist(struct fs_node *n)
{
	pthread_mutex_lock(&nodes_lock);
	unlist_locked(n);
	pthread_mutex_unlock(&nodes_lock);
}

/* The listed node of an inode, counted, or NULL. */
static struct fs_node *node_find(uint32_t ino)
{
	struct fs_node *n;
	pthread_mutex_lock(&nodes_lock);
	for (n = *bucket(ino); n && n->ino != ino; n = n->next)
		;
	if (n && n->refs++ == 0)
		idle_remove(n);
	pthread_mutex_unlock(&nodes_lock);
	return n;
}

/*
 * One user fewer.  The last: a node whose inode has links is kept
 * (false); one with none is unlisted, for the caller to free (true).
 */
bool node_put(struct fs_node *n)
{
	pthread_mutex_lock(&nodes_lock);
	bool last = --n->refs == 0 && n->in.links_count == 0;
	if (last)
		unlist_locked(n);
	else if (n->refs == 0)
		idle_add(n);
	pthread_mutex_unlock(&nodes_lock);
	return last;
}

/*
 * The node of an inode, counted: the one in use, or one read now.  The
 * read is done unlocked, so another thread may list the same inode
 * meanwhile; then that one is used.
 */
struct fs_node *node_get(uint32_t ino, int *err)
{
	struct fs_node *n = node_find(ino), *other;
	if (n)
		return n;
	if (ino == 0 || ino > sb.inodes_count) {
		*err = damaged("an entry names inode %u, past the last", ino);
		return NULL;
	}
	if (!(n = node_alloc(ino))) {
		*err = -ENOMEM;
		return NULL;
	}
	if ((*err = bcache_io(inode_off(ino), &n->in, inode_size, false)) < 0) {
		free(n);
		return NULL;
	}
	if (!inode_csum_ok(ino, &n->in)) {
		free(n);
		*err = damaged("inode %u: a bad checksum", ino);
		return NULL;
	}
	pthread_mutex_lock(&nodes_lock);
	for (other = *bucket(ino); other && other->ino != ino; other = other->next)
		;
	if (other && other->refs++ == 0)
		idle_remove(other);
	if (!other)
		node_list(n);
	pthread_mutex_unlock(&nodes_lock);
	if (other)
		free(n);
	return other ? other : n;
}

/*
 * i_blocks counts 512-byte units (48 bits with huge_file), or blocks if
 * the inode says so (HUGE_FILE_FL).
 */
void iblocks_add(struct fs_node *n, int64_t blocks)
{
	bool huge = has_ro_compat(RO_COMPAT_HUGE_FILE);
	uint64_t v = n->in.blocks_lo | (huge ? (uint64_t)n->in.blocks_hi << 32 : 0);
	v += n->in.flags & HUGE_FILE_FL ? blocks : blocks * (int64_t)(bs / 512);
	n->in.blocks_lo = v;
	n->in.blocks_hi = huge ? v >> 32 : 0;
}

/* A symbolic link short enough to live in the block map itself. */
bool fast_symlink(const struct fs_node *n)
{
	return (n->in.mode & 0170000) == 0120000 && isize(&n->in) < sizeof(n->in.block) &&
	       !(n->in.flags & (EXTENTS_FL | INLINE_DATA_FL));
}

/* ----------------------------------------------------- indirect blocks */

/* A new block for the file: counted in i_blocks. */
static int file_block_alloc(struct fs_node *n, uint64_t goal, uint64_t *out)
{
	int r = block_alloc(goal ? goal : inode_off(n->ino) / bs, out);
	if (r == 0)
		iblocks_add(n, 1);
	return r;
}

/* The indirect map: as bmap(). */
static int ind_bmap(struct fs_node *n, uint64_t lblk, bool alloc, uint64_t *pblk, bool *fresh)
{
	uint64_t ptrs = bs / 4;
	int depth, r;
	uint32_t *slot;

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
		iblocks_add(n, -1);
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
		iblocks_add(n, -1);
		return block_free(blk);
	}
	return 0;
}

static int ind_truncate(struct fs_node *n, uint64_t keep)
{
	uint64_t ptrs = bs / 4, base = NDIR_BLOCKS, span = ptrs;
	int r;

	for (uint64_t i = keep; i < NDIR_BLOCKS; i++) {
		if (n->in.block[i]) {
			iblocks_add(n, -1);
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

/* ------------------------------------------------------- either kind */

/*
 * The physical block of logical block 'lblk' (0: a hole).  With 'alloc'
 * missing blocks, and whatever maps them, are allocated; *fresh then
 * says whether the data block is new (and so holds garbage).  A block
 * outside the file system is damage, never read or written.
 */
int bmap(struct fs_node *n, uint64_t lblk, bool alloc, uint64_t *pblk, bool *fresh)
{
	if (fresh)
		*fresh = false;
	int r = n->in.flags & EXTENTS_FL ? extent_bmap(n, lblk, alloc, pblk, fresh)
					 : ind_bmap(n, lblk, alloc, pblk, fresh);
	if (r == 0 && *pblk && (*pblk < sb.first_data_block || *pblk >= nblocks))
		return damaged("inode %u: block %llu maps to %llu, outside the file system",
			       n->ino, (unsigned long long)lblk, (unsigned long long)*pblk);
	return r;
}

/* Free the file's blocks from logical block 'keep' on. */
int free_blocks_from(struct fs_node *n, uint64_t keep)
{
	if (n->in.flags & EXTENTS_FL)
		return extent_truncate(n, keep);
	return ind_truncate(n, keep);
}

/* Transfer file data in runs of contiguous blocks; holes read as zeros. */
int file_io(struct fs_node *n, uint64_t off, char *buf, size_t len, bool write)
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
		/*
		 * The run goes on while the next blocks follow on the disk.  (A
		 * block allocated here, but not next, is zeroed: it is not
		 * fresh when its turn comes.)
		 */
		for (uint64_t k = 1; done + run < len; k++) {
			uint64_t next;
			size_t more = bs < len - done - run ? bs : len - done - run;
			if ((r = bmap(n, lblk + k, write, &next, &fresh)) < 0)
				return r;
			if (fresh && (next != pblk + k || more < bs) &&
			    (r = bdirect_io(next * bs, zeros, bs, true)) < 0)
				return r;
			if (next != pblk + k)
				break;
			run += more;
		}
		if ((r = bdirect_io(pblk * bs + in, buf + done, run, write)) < 0)
			return r;
		done += run;
	}
	return 0;
}

/* --------------------------------------------------------- releasing */

#define XATTR_MAGIC 0xea020000

/* Drop the inode's hold on its extended attribute block (shared, counted). */
static int xattr_release(struct fs_node *n)
{
	uint64_t blk = n->in.file_acl_lo | (uint64_t)n->in.file_acl_hi << 32;
	int r;
	if (!blk)
		return 0;
	struct buf *b = bread(blk, &r);
	if (!b)
		return r;
	uint32_t *h = b->data;          /* magic, reference count, ... */
	if (h[0] == XATTR_MAGIC && h[1] > 1) {
		h[1]--;
		xattr_block_csum_set(blk, b->data);
		bdirty(b);
		brelse(b);
	} else {
		brelse(b);
		if ((r = block_free(blk)) < 0)
			return r;
	}
	iblocks_add(n, -1);
	n->in.file_acl_lo = 0;
	n->in.file_acl_hi = 0;
	return 0;
}

/* Free an inode whose last link and last user are gone. */
int inode_release(struct fs_node *n)
{
	int r = 0;
	bool is_dir = (n->in.mode & 0170000) == 0040000;

	if (!fast_symlink(n))
		r = free_blocks_from(n, 0);
	if (r == 0)
		r = xattr_release(n);
	if (is_dir)
		dcache_purge(n->ino);
	set_isize(&n->in, 0);
	n->in.dtime = now();
	if (r == 0 && (r = inode_write(n)) == 0)
		r = inode_free(n->ino, is_dir);
	return r;
}
