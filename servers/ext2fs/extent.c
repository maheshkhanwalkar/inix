/*
 * Extent trees (ext4).
 *
 * The root is the inode's block map (a header and 4 entries); a tree
 * of depth d has d levels of index nodes above the leaves, each a
 * header and entries sorted by logical block, with a checksum tail.
 * An index entry covers from its key up to the next one's; a leaf
 * entry maps a run of up to 32768 blocks (32767 if uninitialized: it
 * reads as zeros, and is what fallocate leaves).
 *
 * Writing adds blocks one at a time: a block that goes on from an
 * extent lengthens it, so a file written in order stays a few extents.
 * A full node is split, a new leaf taking only the new extent when it
 * comes after everything (as appending does), and a full root moves
 * into a block of its own, the tree getting a level deeper.  Writing
 * into an uninitialized extent zeroes it on the disk first, which is
 * simpler than splitting it and costs only when fallocate was used.
 */
#include <errno.h>
#include <string.h>
#include "ext2fs.h"

#define MAX_DEPTH       5
#define MAX_INIT_LEN    32768

static unsigned ext_len(const struct ext4_extent *e)
{
	return e->len > MAX_INIT_LEN ? e->len - MAX_INIT_LEN : e->len;
}

static bool ext_uninit(const struct ext4_extent *e)
{
	return e->len > MAX_INIT_LEN;
}

static uint64_t ext_start(const struct ext4_extent *e)
{
	return (uint64_t)e->start_hi << 32 | e->start_lo;
}

static void ext_set(struct ext4_extent *e, uint32_t lblk, uint64_t pblk, uint16_t len)
{
	*e = (struct ext4_extent){ lblk, len, pblk >> 32, (uint32_t)pblk };
}

static uint64_t idx_child(const struct ext4_extent_idx *ix)
{
	return (uint64_t)ix->leaf_hi << 32 | ix->leaf_lo;
}

static void idx_set(struct ext4_extent_idx *ix, uint32_t key, uint64_t child)
{
	*ix = (struct ext4_extent_idx){ key, (uint32_t)child, child >> 32, 0 };
}

static struct ext4_extent *leaf_ents(struct ext4_extent_header *h)
{
	return (void *)(h + 1);
}

static struct ext4_extent_idx *idx_ents(struct ext4_extent_header *h)
{
	return (void *)(h + 1);
}

static struct ext4_extent_header *root(struct fs_node *n)
{
	return (void *)n->in.block;
}

static unsigned block_max(void)
{
	return (bs - sizeof(struct ext4_extent_header)) / sizeof(struct ext4_extent);
}

/* The first key of a node. */
static uint32_t first_key(struct ext4_extent_header *h)
{
	return h->depth ? idx_ents(h)[0].block : leaf_ents(h)[0].block;
}

void extent_init(struct fs_node *n)
{
	n->in.flags |= EXTENTS_FL;
	memset(n->in.block, 0, sizeof(n->in.block));
	*root(n) = (struct ext4_extent_header){ EXT4_EXT_MAGIC, 0, 4, 0, 0 };
}

/* A node on the way from the root to a leaf. */
struct xnode {
	struct ext4_extent_header *h;
	struct buf *b;                  /* NULL: the root, in the inode */
	int pos;                        /* the entry taken (leaf: the last at or before; -1) */
};

static void node_dirty(struct fs_node *n, struct xnode *x)
{
	if (x->b) {
		extent_block_csum_set(n, x->b->data);
		bdirty(x->b);
	}
	/* (The root is in the inode, which the caller writes.) */
}

static void path_release(struct xnode *path, int depth)
{
	for (int l = 0; l <= depth; l++)
		if (path[l].b)
			brelse(path[l].b);
}

static bool header_ok(const struct ext4_extent_header *h, int depth, unsigned max)
{
	return h->magic == EXT4_EXT_MAGIC && h->depth == depth && h->entries <= h->max &&
	       h->max <= max;
}

/* Read a node below the root. */
static struct buf *read_node(struct fs_node *n, uint64_t blk, int depth, int *err)
{
	struct buf *b = bread(blk, err);
	if (!b)
		return NULL;
	if (!header_ok(b->data, depth, block_max()) ||
	    (!bchecked(b) && !extent_block_csum_ok(n, b->data))) {
		brelse(b);
		*err = damaged("inode %u: a bad extent block %llu", n->ino, (unsigned long long)blk);
		return NULL;
	}
	/*
	 * Once is enough: the checksum is checked once the block comes from
	 * the disk (not again each time a lookup passes through it), and our
	 * own changes keep it right (node_dirty).
	 */
	bset_checked(b);
	return b;
}

/* The path to the leaf where lblk is or would be; *depth is the tree's. */
static int find_path(struct fs_node *n, uint64_t lblk, struct xnode *path, int *depth)
{
	struct ext4_extent_header *h = root(n);
	int r, d = h->depth;

	if (d > MAX_DEPTH || !header_ok(h, d, 4))
		return damaged("inode %u: a bad extent tree", n->ino);
	path[0] = (struct xnode){ h, NULL, -1 };
	for (int l = 0;; l++) {
		h = path[l].h;
		if (h->depth == 0) {
			struct ext4_extent *e = leaf_ents(h);
			int k = -1;
			for (int i = 0; i < h->entries && e[i].block <= lblk; i++)
				k = i;
			path[l].pos = k;
			*depth = d;
			return 0;
		}
		if (h->entries == 0) {
			path_release(path, l);
			return damaged("inode %u: an empty extent index", n->ino);
		}
		struct ext4_extent_idx *ix = idx_ents(h);
		int k = 0;
		for (int i = 1; i < h->entries && ix[i].block <= lblk; i++)
			k = i;
		path[l].pos = k;
		struct buf *b = read_node(n, idx_child(&ix[k]), h->depth - 1, &r);
		if (!b) {
			path_release(path, l);
			return r;
		}
		path[l + 1] = (struct xnode){ b->data, b, -1 };
	}
}

/*
 * Look lblk up: *pblk (0: unmapped), *uninit, and *goal, a block near
 * where it would best go.
 */
static int lookup(struct fs_node *n, uint64_t lblk, uint64_t *pblk, bool *uninit, uint64_t *goal)
{
	struct xnode path[MAX_DEPTH + 1];
	int d, r = find_path(n, lblk, path, &d);
	if (r < 0)
		return r;
	struct ext4_extent_header *h = path[d].h;
	struct ext4_extent *e = leaf_ents(h);
	int k = path[d].pos;

	*pblk = 0;
	*uninit = false;
	*goal = 0;
	if (k >= 0) {
		uint64_t start = ext_start(&e[k]);
		if (lblk < (uint64_t)e[k].block + ext_len(&e[k])) {
			*pblk = start + (lblk - e[k].block);
			*uninit = ext_uninit(&e[k]);
		}
		*goal = start + (lblk - e[k].block);
	} else if (h->entries > 0 && ext_start(&e[0]) > e[0].block - lblk) {
		*goal = ext_start(&e[0]) - (e[0].block - lblk);
	}
	path_release(path, d);
	return 0;
}

/* A new tree block (counted in i_blocks), near 'goal'. */
static int tree_block(struct fs_node *n, uint64_t goal, struct buf **b, uint64_t *blk)
{
	int r = block_alloc(goal ? goal : inode_off(n->ino) / bs, blk);
	if (r < 0)
		return r;
	if (!(*b = bget(*blk, &r))) {
		block_free(*blk);
		return r;
	}
	iblocks_add(n, 1);
	return 0;
}

/* The root is full: move it into a block, below a root of one entry. */
static int grow(struct fs_node *n, uint64_t goal)
{
	struct ext4_extent_header *rt = root(n);
	struct buf *b;
	uint64_t blk;
	int r;

	if (rt->depth >= MAX_DEPTH)
		return -EFBIG;
	if ((r = tree_block(n, goal, &b, &blk)) < 0)
		return r;
	struct ext4_extent_header *h = b->data;
	*h = *rt;
	h->max = block_max();
	memcpy(h + 1, rt + 1, rt->entries * sizeof(struct ext4_extent));
	extent_block_csum_set(n, h);
	bdirty(b);
	brelse(b);
	rt->depth++;
	rt->entries = 1;
	idx_set(idx_ents(rt), first_key(h), blk);
	return 0;
}

/*
 * Node l of the path is full, and its parent is not: split it.  A leaf
 * the new extent goes past the end of gets a new sibling with just that
 * extent (*done); otherwise half the entries move (an index node past
 * whose end the key goes moves only its last), and the caller tries
 * again.
 */
static int split(struct fs_node *n, struct xnode *path, int l, uint64_t lblk, uint64_t pblk,
		 bool *done)
{
	struct xnode *x = &path[l], *p = &path[l - 1];
	struct buf *b;
	uint64_t blk;
	int r;

	if ((r = tree_block(n, pblk, &b, &blk)) < 0)
		return r;
	struct ext4_extent_header *nh = b->data;
	*nh = (struct ext4_extent_header){ EXT4_EXT_MAGIC, 0, block_max(), x->h->depth, 0 };
	unsigned cnt = x->h->entries;
	bool at_end = x->pos == (int)cnt - 1;
	if (x->h->depth == 0 && at_end) {
		nh->entries = 1;
		ext_set(leaf_ents(nh), lblk, pblk, 1);
		*done = true;
	} else {
		unsigned at = at_end ? cnt - 1 : cnt / 2;
		memcpy(nh + 1, (struct ext4_extent *)(x->h + 1) + at,
		       (cnt - at) * sizeof(struct ext4_extent));
		nh->entries = cnt - at;
		x->h->entries = at;
		node_dirty(n, x);
	}
	extent_block_csum_set(n, nh);
	bdirty(b);
	brelse(b);

	/* Its index entry, after x's in the parent. */
	struct ext4_extent_idx *pix = idx_ents(p->h);
	memmove(&pix[p->pos + 2], &pix[p->pos + 1],
		(p->h->entries - p->pos - 1) * sizeof(*pix));
	idx_set(&pix[p->pos + 1], *done ? lblk : first_key(nh), blk);
	p->h->entries++;
	node_dirty(n, p);
	return 0;
}

/* The leaf's first key went down to 'key': so must the index entries above it. */
static void lower_keys(struct fs_node *n, struct xnode *path, int d, uint32_t key)
{
	for (int l = d - 1; l >= 0; l--) {
		idx_ents(path[l].h)[path[l].pos].block = key;
		node_dirty(n, &path[l]);
		if (path[l].pos != 0)
			break;
	}
}

/* Map the unmapped block lblk to pblk. */
static int insert(struct fs_node *n, uint64_t lblk, uint64_t pblk)
{
	/* Each round adds an entry, or makes room for one. */
	for (int round = 0; round < 2 * MAX_DEPTH + 4; round++) {
		struct xnode path[MAX_DEPTH + 1];
		int d, r = find_path(n, lblk, path, &d);
		if (r < 0)
			return r;
		struct xnode *leaf = &path[d];
		struct ext4_extent_header *h = leaf->h;
		struct ext4_extent *e = leaf_ents(h);
		int k = leaf->pos;

		/* It goes on from the extent before it... */
		if (k >= 0 && !ext_uninit(&e[k]) && e[k].len < MAX_INIT_LEN &&
		    e[k].block + e[k].len == lblk && ext_start(&e[k]) + e[k].len == pblk) {
			e[k].len++;
			node_dirty(n, leaf);
			path_release(path, d);
			return 0;
		}
		/* ...or comes just before the one after it. */
		if (k + 1 < h->entries && !ext_uninit(&e[k + 1]) && e[k + 1].len < MAX_INIT_LEN &&
		    e[k + 1].block == lblk + 1 && ext_start(&e[k + 1]) == pblk + 1) {
			ext_set(&e[k + 1], lblk, pblk, e[k + 1].len + 1);
			if (k + 1 == 0)
				lower_keys(n, path, d, lblk);
			node_dirty(n, leaf);
			path_release(path, d);
			return 0;
		}
		/* A new extent, if there is room. */
		if (h->entries < h->max) {
			memmove(&e[k + 2], &e[k + 1], (h->entries - k - 1) * sizeof(*e));
			ext_set(&e[k + 1], lblk, pblk, 1);
			h->entries++;
			if (k + 1 == 0 && d > 0)
				lower_keys(n, path, d, lblk);
			node_dirty(n, leaf);
			path_release(path, d);
			return 0;
		}
		/* Room: split the highest full node below one with room, or grow at the root. */
		int l = d;
		while (l > 0 && path[l - 1].h->entries == path[l - 1].h->max)
			l--;
		bool done = false;
		r = l == 0 ? grow(n, pblk) : split(n, path, l, lblk, pblk, &done);
		path_release(path, d);
		if (r < 0 || done)
			return r;
	}
	return -EIO;
}

/* Make the uninitialized extent holding lblk an initialized one of zeros. */
static int initialize(struct fs_node *n, uint64_t lblk)
{
	static char zeros[65536];
	struct xnode path[MAX_DEPTH + 1];
	int d, r = find_path(n, lblk, path, &d);
	if (r < 0)
		return r;
	struct ext4_extent *e = &leaf_ents(path[d].h)[path[d].pos];
	uint64_t at = ext_start(e) * bs, left = (uint64_t)ext_len(e) * bs;
	while (left > 0 && r == 0) {
		size_t chunk = left < sizeof(zeros) ? left : sizeof(zeros);
		r = bdirect_io(at, zeros, chunk, true);
		at += chunk;
		left -= chunk;
	}
	if (r == 0) {
		e->len -= MAX_INIT_LEN;
		node_dirty(n, &path[d]);
	}
	path_release(path, d);
	return r;
}

int extent_bmap(struct fs_node *n, uint64_t lblk, bool alloc, uint64_t *pblk, bool *fresh)
{
	uint64_t p, goal;
	bool uninit;
	int r;

	if (lblk >= 1ull << 32)
		return -EFBIG;
	if ((r = lookup(n, lblk, &p, &uninit, &goal)) < 0)
		return r;
	*pblk = 0;
	if (p && !uninit) {
		*pblk = p;
		return 0;
	}
	if (!alloc)
		return 0;               /* a hole, or zeros */
	if (p) {
		if ((r = initialize(n, lblk)) == 0)
			*pblk = p;
		return r;
	}
	if ((r = block_alloc(goal ? goal : inode_off(n->ino) / bs, &p)) < 0)
		return r;
	iblocks_add(n, 1);
	if ((r = insert(n, lblk, p)) < 0) {
		block_free(p);
		iblocks_add(n, -1);
		return r;
	}
	*pblk = p;
	if (fresh)
		*fresh = true;
	return 0;
}

static int free_run(struct fs_node *n, uint64_t start, uint64_t count)
{
	for (uint64_t i = 0; i < count; i++) {
		int r = block_free(start + i);
		if (r < 0)
			return r;
	}
	iblocks_add(n, -(int64_t)count);
	return 0;
}

/* Free what node h maps from 'keep' on; *empty says whether it has nothing left. */
static int truncate_node(struct fs_node *n, struct xnode *x, uint64_t keep, bool *empty)
{
	struct ext4_extent_header *h = x->h;
	bool changed = false;
	int r = 0;

	if (h->depth == 0) {
		struct ext4_extent *e = leaf_ents(h);
		while (h->entries > 0 && r == 0) {
			struct ext4_extent *last = &e[h->entries - 1];
			unsigned len = ext_len(last);
			if ((uint64_t)last->block + len <= keep)
				break;
			uint64_t from = last->block >= keep ? 0 : keep - last->block;
			r = free_run(n, ext_start(last) + from, len - from);
			changed = true;
			if (from) {
				last->len = from + (ext_uninit(last) ? MAX_INIT_LEN : 0);
				break;
			}
			h->entries--;
		}
	} else {
		struct ext4_extent_idx *ix = idx_ents(h);
		for (int i = h->entries - 1; i >= 0 && r == 0; i--) {
			uint32_t key = ix[i].block;
			uint64_t child = idx_child(&ix[i]);
			struct buf *b = read_node(n, child, h->depth - 1, &r);
			if (!b)
				break;
			struct xnode cx = { b->data, b, -1 };
			bool gone;
			r = truncate_node(n, &cx, keep, &gone);
			brelse(b);
			if (r == 0 && gone) {
				if ((r = free_run(n, child, 1)) < 0)
					break;
				memmove(&ix[i], &ix[i + 1], (h->entries - i - 1) * sizeof(*ix));
				h->entries--;
				changed = true;
			}
			if (key < keep)
				break;          /* the children before end before 'keep' */
		}
	}
	if (changed)
		node_dirty(n, x);
	*empty = h->entries == 0;
	return r;
}

int extent_truncate(struct fs_node *n, uint64_t keep)
{
	struct ext4_extent_header *rt = root(n);
	struct xnode x = { rt, NULL, -1 };
	bool empty;

	if (rt->depth > MAX_DEPTH || !header_ok(rt, rt->depth, 4))
		return damaged("inode %u: a bad extent tree", n->ino);
	int r = truncate_node(n, &x, keep, &empty);
	if (r == 0 && empty)
		rt->depth = 0;          /* an empty tree is an empty leaf */
	return r;
}
