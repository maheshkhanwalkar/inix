/*
 * ext2fs: the second, third and fourth extended file systems.
 *
 *   ext2fs [-r] blk/sd0p2
 *   ext2fs -R blk/sd0p2         recover (below) and exit: fsck.ext2 -p's
 *
 * Layout: the disk is divided into block groups, each with a block
 * bitmap, an inode bitmap and a slice of the inode table; the superblock
 * (at byte 1024) and the group descriptor table that follows it say
 * where.  An inode holds a file's attributes and the map of its blocks:
 * 12 direct block numbers and indirect blocks, or (ext4) a tree of
 * extents.  A directory is a file of variable-length entries: inode,
 * record length, name.  ext3 adds a journal, which ext4 keeps, adding
 * extents, 64-bit block numbers, flexible groups and checksums on all
 * metadata, among others.  The parts of the server are listed in
 * ext2fs.h.
 *
 * What it does with a file system depends on its features:
 *   read-write  ext2; ext3 and ext4 with what mke2fs gives them (journal,
 *               extents, 64bit, flex_bg, metadata_csum, huge_file,
 *               dir_nlink, extra_isize, uninit groups, htree directories,
 *               which lose their index when changed)
 *   read-only   others it can read: quotas, bigalloc, project ids, an
 *               external journal, ...
 *   refused     features it cannot read (inline data, encryption,
 *               meta_bg, ...)
 * A journal that needs recovery is replayed at mount: onto the disk, or
 * mounting read-only, in memory, the disk left alone.  So are orphans
 * (inodes being truncated, or unlinked while open) finished, mounting
 * writable.  With a journal, each commit (libfs makes them every few
 * seconds, and on fsync and sync) is one transaction (journal.c).
 * Damage found while serving is logged and noted in the superblock
 * (damaged), for fsck.ext2 -p to check at the next boot; until a check
 * clears the note, the file system is mounted read-only.
 *
 * Metadata (bitmaps, inodes, directories, map blocks) goes through the
 * block cache in file system blocks; file data goes by bdirect_io, in
 * runs of contiguous blocks, through libfs's file data cache.
 *
 * Lookups and reads run in several threads at once, and the rest alone
 * (<inix/fs.h>): the table of inodes in use is locked (inode.c), and so
 * is the directory entry cache (dcache.c); nothing else the looking
 * operations reach changes.
 */
#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <time.h>
#include <inix/fs.h>
#include "ext2fs.h"

/* Features: what can be read at all, and what can also be written. */
#define INCOMPAT_READ   (INCOMPAT_FILETYPE | INCOMPAT_RECOVER | INCOMPAT_EXTENTS | \
			 INCOMPAT_64BIT | INCOMPAT_FLEX_BG | INCOMPAT_CSUM_SEED | INCOMPAT_LARGEDIR)
#define INCOMPAT_WRITE  INCOMPAT_READ
#define RO_COMPAT_WRITE (RO_COMPAT_SPARSE_SUPER | RO_COMPAT_LARGE_FILE | RO_COMPAT_HUGE_FILE | \
			 RO_COMPAT_GDT_CSUM | RO_COMPAT_DIR_NLINK | RO_COMPAT_EXTRA_ISIZE | \
			 RO_COMPAT_METADATA_CSUM)

/* The mounted file system (see ext2fs.h). */
struct bdev dev;
struct ext2_super sb;
struct ext2_gd *gds;
uint32_t ngroups;
unsigned bs, desc_size, inode_size;
uint64_t nblocks;
bool readonly, sb_dirty, metadata_csum, group_csum;
uint32_t csum_seed;

uint32_t now(void)
{
	return time(NULL);
}

static const char *device;

/*
 * Damage found (a bad checksum, an entry or block number that cannot
 * be): logged, the first few times, and noted in the superblock
 * (STATE_ERROR) at the next commit, so that fsck.ext2 -p checks the
 * file system at the next boot.  The request fails (-EIO, returned);
 * the rest of the file system is served on.  From any thread.
 */
int damaged(const char *fmt, ...)
{
	static unsigned logged;
	char what[160];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(what, sizeof(what), fmt, ap);
	va_end(ap);
	unsigned n = __atomic_fetch_add(&logged, 1, __ATOMIC_RELAXED);
	if (n < 10)
		syslog(LOG_ERR, "%s: %s%s", device, what,
		       n == 9 ? " (no more damage logged)" : "");
	if (!readonly && !(__atomic_fetch_or(&sb.state, STATE_ERROR, __ATOMIC_RELAXED) &
			   STATE_ERROR)) {
		__atomic_store_n(&sb_dirty, true, __ATOMIC_RELAXED);
		fs_changed();
	}
	return -EIO;
}

static int e_commit(void);
static void e_put(struct fs_node *n);

/*
 * Blocks freed are not reused before the commit that frees them
 * (group.c).  When space is short and some are waiting, a request that
 * may allocate commits first, at its start, so that it does not fail
 * for want of them: no request takes more than a few hundred blocks
 * (its bulk data is at most 64 KiB).
 */
#define LOW_SPACE 1024

static int make_room(void)
{
	return blocks_freed() && free_blocks_count() < LOW_SPACE ? e_commit() : 0;
}

/* ------------------------------------------------------------- paths */

/* Find the inode of a path: each name from the entry cache, else its directory. */
static int resolve(const char *path, uint32_t *ino)
{
	uint32_t cur = ROOT_INO, next;
	struct entry e;
	int r;

	while (*path) {
		size_t len = strcspn(path, "/");
		if (len == 0) {
			path++;
			continue;
		}
		if (!dcache_find(cur, path, len, &next)) {
			struct fs_node *dir = node_get(cur, &r);
			if (!dir)
				return r;
			r = dir_find(dir, path, len, &e);
			e_put(dir);
			if (r < 0 && r != -ENOENT)
				return r;
			next = r < 0 ? 0 : e.ino;
			dcache_enter(cur, path, len, next);
		}
		if (!next)
			return -ENOENT;
		cur = next;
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
		e_put(*dir);
		return -ENOTDIR;
	}
	return 0;
}

/* ---------------------------------------------------------- operations */

static int e_lookup(const char *path, struct fs_node **np)
{
	uint32_t ino;
	int r = resolve(path, &ino);
	if (r < 0)
		return r;
	*np = node_get(ino, &r);
	return *np ? 0 : r;
}

/*
 * The last user of an inode unlinked while open lets it go.  That user
 * is an open file being closed, or the unlink itself: never a request
 * running beside others (which reach inodes by their paths), so the
 * release, which modifies, runs alone (<inix/fs.h>).
 */
static void e_put(struct fs_node *n)
{
	if (!node_put(n))
		return;
	if (n->in.links_count == 0 && !readonly)
		inode_release(n);
	free(n);
}

static int e_stat(struct fs_node *n, struct stat *st)
{
	const struct ext2_inode *in = &n->in;
	uint64_t blocks = in->blocks_lo |
			  (has_ro_compat(RO_COMPAT_HUGE_FILE) ? (uint64_t)in->blocks_hi << 32 : 0);
	if (in->flags & HUGE_FILE_FL)
		blocks *= bs / 512;
	*st = (struct stat){
		.st_ino = n->ino,
		.st_mode = in->mode,
		.st_nlink = in->links_count,
		.st_uid = in->uid | (uint32_t)in->uid_hi << 16,
		.st_gid = in->gid | (uint32_t)in->gid_hi << 16,
		.st_size = S_ISREG(in->mode) || S_ISLNK(in->mode) || S_ISDIR(in->mode) ? isize(in)
											: in->size_lo,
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
	if (fast_symlink(n)) {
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

/* The largest file: 2 GiB without large_file, else what its block map can map. */
static uint64_t max_size(const struct fs_node *n)
{
	if (!has_ro_compat(RO_COMPAT_LARGE_FILE))
		return 0x7fffffff;
	if (n->in.flags & EXTENTS_FL)
		return (uint64_t)bs << 32;
	return 1ull << 40;
}

static ssize_t e_write(struct fs_node *n, off_t off, const void *buf, size_t len)
{
	static const char zeros[65536];
	int r;

	if (S_ISDIR(n->in.mode))
		return -EISDIR;
	if (!S_ISREG(n->in.mode))
		return -EINVAL;
	if (off < 0 || (uint64_t)off + len > max_size(n))
		return -EFBIG;
	if ((r = make_room()) < 0)
		return r;
	/*
	 * Writing past the end leaves a hole, which reads as zeros; but the
	 * rest of the old last block may hold what was cut off it.
	 */
	uint64_t size = isize(&n->in);
	if (size < (uint64_t)off) {
		uint64_t tail = size % bs ? bs - size % bs : 0;
		if (tail > (uint64_t)off - size)
			tail = off - size;
		if (tail && (r = file_io(n, size, (char *)zeros, tail, true)) < 0)
			return r;
		set_isize(&n->in, off);
	}
	if (len && (r = file_io(n, off, (char *)buf, len, true)) < 0) {
		inode_write(n);                 /* keep the blocks it got */
		return r;
	}
	if ((uint64_t)off + len > isize(&n->in))
		set_isize(&n->in, off + len);
	n->in.mtime = n->in.ctime = now();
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

/* A new inode's attributes; files and directories get extents on ext4. */
static void init_inode(struct fs_node *n, uint16_t mode, uid_t uid, gid_t gid)
{
	static uint32_t generation;
	n->in.mode = mode;
	set_owner(&n->in, uid, gid);
	n->in.links_count = 1;
	n->in.atime = n->in.ctime = n->in.mtime = now();
	n->in.generation = now() ^ (n->ino * 0x9e3779b1u) ^ generation++;
	if (inode_size > 128) {
		uint16_t extra = sb.want_extra_isize ? sb.want_extra_isize : 32;
		if (extra > inode_size - 128)
			extra = inode_size - 128;
		memcpy(n->extra, &extra, 2);
	}
	if (has_incompat(INCOMPAT_EXTENTS) && (S_ISREG(mode) || S_ISDIR(mode)))
		extent_init(n);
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
	int r = make_room();
	if (r < 0)
		return r;
	r = resolve_parent(path, &dir, &name, &len);

	if (r < 0)
		return r;
	if ((r = dir_find(dir, name, len, &e)) != -ENOENT) {
		r = r == 0 ? -EEXIST : r;
		goto out;
	}
	if (S_ISDIR(mode) && dir->in.links_count >= LINK_MAX_COUNT - 1 &&
	    !has_ro_compat(RO_COMPAT_DIR_NLINK)) {
		r = -EMLINK;
		goto out;
	}
	if ((r = inode_alloc(dir->ino, S_ISDIR(mode), &ino)) < 0)
		goto out;
	if (!(n = node_new(ino))) {
		inode_free(ino, S_ISDIR(mode));
		r = -ENOMEM;
		goto out;
	}
	init_inode(n, mode, uid, gid);

	if (S_ISDIR(mode)) {
		/* "." and ".." in the first block; the parent gains a link. */
		if ((r = dir_init(n, dir->ino)) < 0)
			goto undo;
		n->in.links_count = 2;
		dir_link_inc(dir);
	}
	if ((r = inode_write(n)) < 0 || (r = dir_add(dir, name, len, ino, mode_to_ft(mode))) < 0)
		goto undo;
	*np = n;
	goto out;
undo:
	if (S_ISDIR(mode))
		dir_link_dec(dir);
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
	if (len < sizeof(n->in.block)) {
		memcpy(n->in.block, target, len);
	} else {
		if (has_incompat(INCOMPAT_EXTENTS))
			extent_init(n);
		r = file_io(n, 0, (char *)target, len, true);
	}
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
	int r = make_room();
	if (r < 0 || (r = resolve(from, &ino)) < 0)
		return r;
	if (!(n = node_get(ino, &r)))
		return r;
	if (n->in.links_count >= LINK_MAX_COUNT)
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
	/* A directory's "." is a link too (and one of many counts 1). */
	if (S_ISDIR(n->in.mode) && n->in.links_count <= 1)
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
		dir_link_dec(dir);      /* its ".." */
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
	if ((r = make_room()) < 0)
		return r;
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
			dir_link_dec(ddir);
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
		dir_link_dec(sdir);
		dir_link_inc(ddir);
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

static int e_utimes(struct fs_node *n, time_t atime, time_t mtime)
{
	n->in.atime = atime;
	n->in.mtime = mtime;
	n->in.ctime = now();
	return inode_write(n);
}

static int e_statfs(struct statvfs *sv)
{
	bool is64 = has_incompat(INCOMPAT_64BIT);
	uint64_t free = free_blocks_count() + blocks_freed();      /* (free from the next commit) */
	uint64_t reserved = sb.r_blocks_count_lo | (is64 ? (uint64_t)sb.r_blocks_count_hi << 32 : 0);

	sv->f_bsize = sv->f_frsize = bs;
	sv->f_blocks = nblocks;
	sv->f_bfree = free;
	sv->f_bavail = free > reserved ? free - reserved : 0;
	sv->f_files = sb.inodes_count;
	sv->f_ffree = sv->f_favail = sb.free_inodes;
	return 0;
}

/*
 * A commit: first what changes in memory (the blocks freed by this
 * transaction released, the group descriptors and superblock into their
 * blocks), alone; then (e_sync) the blocks written, through the journal
 * if there is one, which changes nothing a reader looks at, so readers
 * may go on meanwhile (libfs).
 */
static int e_sync_prepare(void)
{
	return groups_write();
}

static int e_sync(void)
{
	return journaling ? journal_commit() : bflush();
}

/* Both, from within a request or at mount (alone). */
static int e_commit(void)
{
	int r = e_sync_prepare();
	return r < 0 ? r : e_sync();
}

/* A transaction about to outgrow the journal is committed at once. */
static bool e_sync_due(void)
{
	return journaling && journal_nearly_full();
}

/* Mark the file system cleanly unmounted (the final sync writes it). */
static int e_unmount(void)
{
	sb.state |= STATE_VALID;
	sb.feature_incompat &= ~INCOMPAT_RECOVER;
	sb_dirty = true;
	return 0;
}

/* ------------------------------------------------------------ mounting */

static int read_super(void)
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
	metadata_csum = has_ro_compat(RO_COMPAT_METADATA_CSUM);
	if (metadata_csum) {
		if (sb.checksum_type != 1) {
			fprintf(stderr, "ext2fs: unknown checksum type %u\n", sb.checksum_type);
			return -ENOTSUP;
		}
		if (sb.checksum != super_csum(&sb)) {
			fprintf(stderr, "ext2fs: bad superblock checksum\n");
			return -EIO;
		}
	}
	csum_seed = has_incompat(INCOMPAT_CSUM_SEED) ? sb.checksum_seed : crc32c(~0u, sb.uuid, 16);
	group_csum = metadata_csum || has_ro_compat(RO_COMPAT_GDT_CSUM);
	return 0;
}

/*
 * Inodes left by a crash: unlinked while open (freed now), or being
 * truncated (finished now).  They are chained through i_dtime.
 */
static int orphans(void)
{
	uint32_t ino = sb.last_orphan;
	int r = 0;

	for (uint32_t k = 0; ino && k < sb.inodes_count && r == 0; k++) {
		struct fs_node *n = node_get(ino, &r);
		if (!n)
			break;
		ino = n->in.dtime;
		if (n->in.links_count == 0) {
			r = inode_release(n);
		} else {
			r = free_blocks_from(n, (isize(&n->in) + bs - 1) / bs);
			n->in.dtime = 0;
			if (r == 0)
				r = inode_write(n);
		}
		node_unlist(n);
		free(n);
	}
	sb.last_orphan = 0;
	sb_dirty = true;
	return r;
}

static bool replayed_in_memory;         /* the disk's journal still to replay */

/* Why the file system cannot be written, or NULL. */
static const char *unwritable(void)
{
	if ((sb.feature_incompat & ~INCOMPAT_WRITE) || (sb.feature_ro_compat & ~RO_COMPAT_WRITE))
		return "features this driver cannot write";
	return NULL;
}

/*
 * Start writing, the device claimed: the journal opened, and the file
 * system marked as not clean while mounted (e_unmount says it is again:
 * with a journal, "needs recovery" says so, as Linux has it), orphans
 * finished.
 */
static int make_writable(void)
{
	int r;

	if (has_compat(COMPAT_HAS_JOURNAL) && (r = journal_open()) < 0) {
		fprintf(stderr, "ext2fs: %s: read-only\n", r == -ENOTSUP ?
			"a journal this driver cannot write" : "a bad journal");
		return -EROFS;
	}
	if (journaling) {
		sb.feature_incompat |= INCOMPAT_RECOVER;
	} else {
		if (!(sb.state & STATE_VALID))
			fprintf(stderr, "ext2fs: not cleanly unmounted: check it (fsck.ext2)\n");
		sb.state &= ~STATE_VALID;
	}
	sb.mtime = now();
	sb.mnt_count++;
	if ((r = super_write()) < 0 || (r = bflush()) < 0 || (r = bdev_sync(&dev)) < 0)
		return r;
	if (sb.last_orphan && ((r = orphans()) < 0 || (r = e_commit()) < 0))
		return r;
	return 0;
}

static int mount_fs(bool *ro)
{
	int r;

	if ((r = read_super()) < 0)
		return r;
	if (sb.feature_incompat & ~INCOMPAT_READ || has_incompat(INCOMPAT_JOURNAL_DEV)) {
		fprintf(stderr, "ext2fs: unsupported features (incompat %#x)\n",
			sb.feature_incompat & ~INCOMPAT_READ);
		return -ENOTSUP;
	}

	bs = 1024u << sb.log_block_size;
	inode_size = sb.inode_size;
	desc_size = 32;
	if (has_incompat(INCOMPAT_64BIT)) {
		if (sb.desc_size != 64) {
			fprintf(stderr, "ext2fs: group descriptors of %u bytes\n", sb.desc_size);
			return -ENOTSUP;
		}
		desc_size = 64;
	}
	nblocks = sb.blocks_count_lo |
		  (has_incompat(INCOMPAT_64BIT) ? (uint64_t)sb.blocks_count_hi << 32 : 0);
	if (inode_size < 128 || inode_size > bs || (inode_size & (inode_size - 1)) ||
	    bs % dev.sector_size || nblocks * (bs / dev.sector_size) > dev.sectors ||
	    sb.first_data_block >= nblocks)
		return -EINVAL;
	ngroups = (nblocks - sb.first_data_block + sb.blocks_per_group - 1) / sb.blocks_per_group;
	if ((uint64_t)ngroups * sb.inodes_per_group < sb.inodes_count)
		return -EINVAL;
	if ((r = bcache_init(&dev, bs, 1024)) < 0 || (r = groups_load()) < 0)
		return r;

	if (has_incompat(INCOMPAT_RECOVER)) {
		if (!has_compat(COMPAT_HAS_JOURNAL)) {
			fprintf(stderr, "ext2fs: needs recovery, but has no journal\n");
			return -EIO;
		}
		if ((r = journal_recover(*ro)) < 0) {
			fprintf(stderr, "ext2fs: cannot recover the journal: %s\n", strerror(-r));
			return r;
		}
		/* The replayed blocks may hold the superblock and descriptors. */
		if ((r = read_super()) < 0 || (r = groups_load()) < 0)
			return r;
		sb.feature_incompat &= ~INCOMPAT_RECOVER;
		replayed_in_memory = *ro;
		if (!*ro && ((r = super_write()) < 0 || (r = bflush()) < 0))
			return r;
	}
	/* (Damage noted: read-only until checked, as remounting is.) */
	if (sb.state & STATE_ERROR) {
		fprintf(stderr, "ext2fs: damage was found on it: check it (fsck.ext2)%s\n",
			*ro ? "" : "; read-only");
		*ro = true;
	}
	if (*ro)
		return 0;
	const char *why = unwritable();
	if (why) {
		fprintf(stderr, "ext2fs: %s: read-only\n", why);
		*ro = true;
		return 0;
	}
	if ((r = make_writable()) == -EROFS) {
		*ro = true;
		return 0;
	}
	return r;
}

static struct fs_ops ext2fs_ops, writable_ops;

/*
 * mount -u: mounted read-only, made writable in place.  A journal
 * replayed in memory (bdev_overlay) is replayed onto the disk, which
 * then holds what the overlay did, and so do the caches.  Not while
 * damage is noted (fsck.ext2 left errors, say): the root stays
 * read-only after a boot whose check could not repair it.
 */
static int e_remount(void)
{
	int r;

	if (unwritable())
		return -EROFS;
	if (sb.state & STATE_ERROR) {
		fprintf(stderr, "ext2fs: %s: damage was found on it: check it first (fsck.ext2 -y)\n",
			device);
		return -EROFS;          /* (EUCLEAN, but musl has no words for it) */
	}
	if ((r = bdev_claim(&dev)) < 0)
		return r;
	if (replayed_in_memory) {
		if ((r = journal_recover(false)) < 0)
			return r;
		bdev_overlay_drop(&dev);
		replayed_in_memory = false;
	}
	if ((r = make_writable()) < 0)
		return r;
	readonly = false;
	ext2fs_ops = writable_ops;
	return 0;
}

static struct fs_ops ext2fs_ops = {
	.concurrent = true, .remount = e_remount,
	.lookup = e_lookup, .put = e_put, .stat = e_stat, .read = e_read,
	.readdir = e_readdir, .write = e_write, .truncate = e_truncate,
	.create = e_create, .mkdir = e_mkdir, .unlink = e_unlink, .rmdir = e_rmdir,
	.rename = e_rename, .symlink = e_symlink, .link = e_link, .statfs = e_statfs,
	.chmod = e_chmod, .chown = e_chown, .utimes = e_utimes, .sync = e_sync,
	.sync_prepare = e_sync_prepare, .sync_due = e_sync_due, .unmount = e_unmount,
};

int main(int argc, char **argv)
{
	bool recover = argc > 2 && strcmp(argv[1], "-R") == 0;
	readonly = argc > 2 && strcmp(argv[1], "-r") == 0;
	device = argc > 1 ? argv[readonly || recover ? 2 : 1] : NULL;
	int r;

	if (!device) {
		fprintf(stderr, "usage: ext2fs [-r | -R] device\n");
		return 2;
	}
	openlog("ext2fs", 0, LOG_DAEMON);
	csum_init();
	if ((r = bdev_open(&dev, device, readonly)) < 0) {
		fprintf(stderr, "ext2fs: %s: %s\n", device,
			r == -EBUSY ? "in use (mounted, or being made or checked)" : strerror(-r));
		return 1;
	}
	if ((r = mount_fs(&readonly)) < 0) {
		fprintf(stderr, "ext2fs: %s: %s\n", device,
			r == -EINVAL ? "not an ext2, ext3 or ext4 file system" : strerror(-r));
		return 1;
	}
	if (recover) {
		/* Mounted (journal replayed, orphans finished): unmount it at once. */
		if (readonly) {
			fprintf(stderr, "ext2fs: %s: cannot be written\n", device);
			return 1;
		}
		if ((r = e_unmount()) < 0 || (r = e_commit()) < 0 || (r = bsync()) < 0) {
			fprintf(stderr, "ext2fs: %s: %s\n", device, strerror(-r));
			return 1;
		}
		return 0;
	}
	writable_ops = ext2fs_ops;
	if (readonly) {
		dev.readonly = true;
		ext2fs_ops.write = NULL;
		ext2fs_ops.truncate = NULL;
		ext2fs_ops.create = NULL;
		ext2fs_ops.mkdir = NULL;
		ext2fs_ops.unlink = NULL;
		ext2fs_ops.rmdir = NULL;
		ext2fs_ops.rename = NULL;
		ext2fs_ops.symlink = NULL;
		ext2fs_ops.link = NULL;
		ext2fs_ops.chmod = NULL;
		ext2fs_ops.chown = NULL;
		ext2fs_ops.utimes = NULL;
		ext2fs_ops.sync = NULL;
		ext2fs_ops.sync_prepare = NULL;
		ext2fs_ops.sync_due = NULL;
		ext2fs_ops.unmount = NULL;
	}
	fs_serve(&ext2fs_ops);
}
