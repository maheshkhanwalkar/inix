/*
 * Directories: files of variable-length entries (inode, record length,
 * name), never crossing a block.
 *
 * With metadata_csum a block ends in a tail: an empty 12-byte entry
 * holding the block's checksum, which the entries before it stop short
 * of.  A large directory may be hashed (an htree, INDEX_FL): its first
 * block and its index blocks look like blocks of unused entries, and
 * the leaves are ordinary blocks, so it is read like any other.  Before
 * changing one, the index is dropped (it would go stale): the index
 * blocks are made into empty entry blocks with tails, so the directory
 * is a plain one, as Linux and e2fsck accept.
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "ext2fs.h"

static unsigned dirent_size(unsigned name_len)
{
	return (8 + name_len + 3) & ~3u;
}

/* Where the entries of a block end: before the tail, with checksums. */
static unsigned entries_end(void)
{
	return metadata_csum ? bs - DIR_TAIL_SIZE : bs;
}

uint8_t mode_to_ft(uint16_t mode)
{
	switch (mode & S_IFMT) {
	case S_IFREG: return FT_REG;
	case S_IFDIR: return FT_DIR;
	case S_IFCHR: return FT_CHR;
	case S_IFBLK: return FT_BLK;
	case S_IFIFO: return FT_FIFO;
	case S_IFSOCK: return FT_SOCK;
	case S_IFLNK: return FT_SYMLINK;
	default:      return FT_UNKNOWN;
	}
}

static uint8_t ft(uint8_t type)
{
	return has_incompat(INCOMPAT_FILETYPE) ? type : 0;
}

static void put_tail(void *block)
{
	if (!metadata_csum)
		return;
	struct ext2_dirent *t = (void *)((char *)block + bs - DIR_TAIL_SIZE);
	*t = (struct ext2_dirent){ 0, DIR_TAIL_SIZE, 0, DIR_TAIL_FT };
	memset((char *)block + bs - 4, 0, 4);
}

static void dir_dirty(struct fs_node *dir, struct buf *b)
{
	dir_block_csum_set(dir, b->data);
	bdirty(b);
}

/* Read the directory block holding byte 'pos'; NULL in *b for a hole. */
static int dir_block(struct fs_node *dir, uint64_t pos, struct buf **b)
{
	uint64_t pblk;
	int r = bmap(dir, pos / bs, false, &pblk, NULL);
	*b = NULL;
	if (r < 0 || !pblk)
		return r;
	if (!(*b = bread(pblk, &r)))
		return r;
	if (!bchecked(*b) && !dir_block_csum_ok(dir, (*b)->data)) {
		brelse(*b);
		*b = NULL;
		return damaged("directory %u, block %llu: a bad checksum", dir->ino,
			       (unsigned long long)pblk);
	}
	bset_checked(*b);               /* (our own changes keep the checksum right) */
	return 0;
}

/* Is the entry at 'off' of a directory block sane? */
static bool dirent_ok(const struct ext2_dirent *d, unsigned off)
{
	return d->rec_len >= 8 && d->rec_len % 4 == 0 && off + d->rec_len <= bs &&
	       8u + d->name_len <= d->rec_len;
}

static bool is_tail(const struct ext2_dirent *d, unsigned off)
{
	return off == bs - DIR_TAIL_SIZE && d->inode == 0 && d->rec_len == DIR_TAIL_SIZE &&
	       d->name_len == 0 && d->file_type == DIR_TAIL_FT;
}

/* The next entry in use from byte *pos on: 1, 0 at the end, or -errno. */
int dir_next(struct fs_node *dir, uint64_t *pos, struct entry *e)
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
			/* (Mid-block, the position may be a bad one a reader gave.) */
			return off ? -EIO : damaged("directory %u: a bad entry at %llu",
						    dir->ino, (unsigned long long)*pos);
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

/* (A block at a time, its entries looked at in place: a big directory is searched quickly.) */
int dir_find(struct fs_node *dir, const char *name, size_t len, struct entry *e)
{
	if (!S_ISDIR(dir->in.mode))
		return -ENOTDIR;
	uint64_t size = isize(&dir->in);
	for (uint64_t pos = 0; pos < size; pos += bs) {
		struct buf *b;
		int r = dir_block(dir, pos, &b);
		if (r < 0)
			return r;
		for (unsigned off = 0; b && off < bs;) {
			const struct ext2_dirent *d = (const void *)((char *)b->data + off);
			if (!dirent_ok(d, off)) {
				brelse(b);
				return damaged("directory %u: a bad entry at %llu", dir->ino,
					       (unsigned long long)pos + off);
			}
			if (d->inode && d->name_len == len && memcmp(d->name, name, len) == 0) {
				e->ino = d->inode;
				e->type = has_incompat(INCOMPAT_FILETYPE) ? d->file_type : FT_UNKNOWN;
				memcpy(e->name, d->name, len);
				e->name[len] = '\0';
				e->pos = pos + off;
				brelse(b);
				return 0;
			}
			off += d->rec_len;
		}
		if (b)
			brelse(b);
	}
	return -ENOENT;
}

/* ------------------------------------------------------- dropping an index */

/* The logical blocks an index block points to (entries at 'at': limit, count, then hash+block). */
static uint32_t *index_children(const uint8_t *block, unsigned at, unsigned *count)
{
	uint16_t n;
	memcpy(&n, block + at + 2, 2);
	unsigned max = (bs - at) / 8;
	if (n > max)
		n = max;
	uint32_t *v = malloc((n ? n : 1) * sizeof(*v));
	if (v)
		for (unsigned i = 0; i < n; i++)
			memcpy(&v[i], block + at + 8 * i + 4, 4);
	*count = v ? n : 0;
	return v;
}

/* Make index block 'lblk' (with 'below' index levels under it) an empty entry block. */
static int unindex_node(struct fs_node *dir, uint32_t lblk, int below)
{
	uint64_t pblk;
	struct buf *b;
	unsigned count = 0;
	int r = bmap(dir, lblk, false, &pblk, NULL);
	if (r < 0)
		return r;
	if (!pblk)
		return damaged("directory %u: a hole in its index", dir->ino);
	if (!(b = bread(pblk, &r)))
		return r;
	uint32_t *kids = below > 0 ? index_children(b->data, 8, &count) : NULL;
	memset(b->data, 0, bs);
	*(struct ext2_dirent *)b->data = (struct ext2_dirent){ 0, entries_end(), 0, 0 };
	put_tail(b->data);
	dir_dirty(dir, b);
	brelse(b);
	for (unsigned i = 0; i < count && r == 0; i++)
		r = unindex_node(dir, kids[i], below - 1);
	free(kids);
	return r;
}

/* Changing a hashed directory: drop its index first. */
static int unindex(struct fs_node *dir)
{
	if (!(dir->in.flags & INDEX_FL))
		return 0;
	dir->in.flags &= ~INDEX_FL;
	if (!metadata_csum)
		return 0;       /* the index blocks read as empty entries already */

	/* The root: ".", then ".." spanning the index information and entries. */
	struct buf *b;
	unsigned count = 0;
	int r = dir_block(dir, 0, &b);
	if (r < 0)
		return r;
	if (!b)
		return damaged("directory %u: no first block", dir->ino);
	uint8_t *p = b->data;
	int levels = p[30];
	uint32_t *kids = levels > 0 ? index_children(p, 24 + p[29], &count) : NULL;
	struct ext2_dirent *dotdot = (void *)(p + 12);
	dotdot->rec_len = entries_end() - 12;
	memset(p + 24, 0, bs - 24);
	put_tail(p);
	dir_dirty(dir, b);
	brelse(b);
	for (unsigned i = 0; i < count && r == 0; i++)
		r = unindex_node(dir, kids[i], levels - 1);
	free(kids);
	return r;
}

static void dir_touch(struct fs_node *dir)
{
	dir->in.mtime = dir->in.ctime = now();
}

/* ---------------------------------------------------------- changing */

int dir_add(struct fs_node *dir, const char *name, size_t len, uint32_t ino, uint8_t type)
{
	unsigned need = dirent_size(len);
	uint64_t size = isize(&dir->in);
	int r;

	dcache_drop(dir->ino, name, len);       /* (it was not there) */
	if ((r = unindex(dir)) < 0)
		return r;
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
				return damaged("directory %u: a bad entry at %llu", dir->ino,
					       (unsigned long long)pos + off);
			}
			if (is_tail(d, off))
				break;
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
				d->file_type = ft(type);
				memcpy(d->name, name, len);
				dir_dirty(dir, b);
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
	*d = (struct ext2_dirent){ ino, entries_end(), len, ft(type) };
	memcpy(d->name, name, len);
	put_tail(b->data);
	dir_dirty(dir, b);
	brelse(b);
	set_isize(&dir->in, size + bs);
	dir_touch(dir);
	return inode_write(dir);
}

/* Remove the entry at byte 'pos', joining its space to the one before. */
int dir_remove(struct fs_node *dir, uint64_t pos)
{
	struct buf *b;
	int r = unindex(dir);
	if (r < 0 || (r = dir_block(dir, pos, &b)) < 0)
		return r;
	if (!b)
		return damaged("directory %u: a hole where an entry was", dir->ino);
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
		return damaged("directory %u: a bad entry before %llu", dir->ino,
			       (unsigned long long)pos);
	}
	struct ext2_dirent *d = (void *)((char *)b->data + target);
	dcache_drop(dir->ino, d->name, d->name_len);
	if (has_prev)
		((struct ext2_dirent *)((char *)b->data + prev))->rec_len += d->rec_len;
	else
		d->inode = 0;
	dir_dirty(dir, b);
	brelse(b);
	dir_touch(dir);
	return inode_write(dir);
}

/* Point a directory's ".." at a new parent. */
int dir_set_parent(struct fs_node *dir, uint32_t parent)
{
	uint64_t pos = 0;
	struct entry e;
	int r = unindex(dir);
	if (r < 0)
		return r;
	while ((r = dir_next(dir, &pos, &e)) > 0) {
		if (strcmp(e.name, "..") == 0) {
			struct buf *b;
			if ((r = dir_block(dir, e.pos, &b)) < 0)
				return r;
			if (!b)
				return damaged("directory %u: a hole where .. was", dir->ino);
			((struct ext2_dirent *)((char *)b->data + e.pos % bs))->inode = parent;
			dir_dirty(dir, b);
			brelse(b);
			return 0;
		}
	}
	return r < 0 ? r : damaged("directory %u: no ..", dir->ino);
}

int dir_empty(struct fs_node *dir)
{
	uint64_t pos = 0;
	struct entry e;
	int r;
	while ((r = dir_next(dir, &pos, &e)) > 0)
		if (strcmp(e.name, ".") != 0 && strcmp(e.name, "..") != 0)
			return 0;
	return r < 0 ? r : 1;
}

/* A new directory's first block: "." and "..". */
int dir_init(struct fs_node *dir, uint32_t parent)
{
	uint64_t pblk;
	struct buf *b;
	int r;
	if ((r = bmap(dir, 0, true, &pblk, NULL)) < 0 || !(b = bget(pblk, &r)))
		return r;
	struct ext2_dirent *d = b->data;
	*d = (struct ext2_dirent){ dir->ino, 12, 1, ft(FT_DIR) };
	memcpy(d->name, ".", 1);
	d = (void *)((char *)b->data + 12);
	*d = (struct ext2_dirent){ parent, entries_end() - 12, 2, ft(FT_DIR) };
	memcpy(d->name, "..", 2);
	put_tail(b->data);
	dir_dirty(dir, b);
	brelse(b);
	set_isize(&dir->in, bs);
	return 0;
}

/*
 * A subdirectory's ".." is a link to its parent.  With dir_nlink a
 * directory with too many to count has a link count of 1.
 */
void dir_link_inc(struct fs_node *dir)
{
	if (dir->in.links_count == 1)
		return;
	if (dir->in.links_count + 1 >= LINK_MAX_COUNT && has_ro_compat(RO_COMPAT_DIR_NLINK))
		dir->in.links_count = 1;
	else
		dir->in.links_count++;
}

void dir_link_dec(struct fs_node *dir)
{
	if (dir->in.links_count > 2)
		dir->in.links_count--;
}
