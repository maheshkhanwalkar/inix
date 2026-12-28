/*
 * Block devices and a block cache for file system servers (libfs).
 *
 * A file system reads its metadata through the cache in blocks of its
 * own size: bread() returns a buffer that stays valid until brelse().
 * Modified buffers are marked with bdirty() and written by bflush() (or
 * when they are evicted, unless the file system keeps them for its
 * journal: bcache_keep_dirty).  libfs calls the file system's sync
 * operation to commit (see <inix/fs.h>), then bsync() on an explicit
 * sync, so file systems just make their sync call bflush().
 *
 * The cache may be used by several threads at once (bcache.c), but a
 * buffer's contents are the file system's to keep consistent: blocks
 * are only modified by requests that run alone.
 */
#ifndef _INIX_BCACHE_H_
#define _INIX_BCACHE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct bdev_overlay;

struct bdev {
	int handle;                     /* the device in the block driver */
	uint64_t sectors;
	unsigned sector_size;
	bool readonly;
	struct bdev_overlay *overlay;   /* (bdev_overlay) */
};

/*
 * Open a block device by its name service name, e.g. "blk/sd0p1", or
 * its path, "/srv/blk/sd0p1"; claimed (BLK_CLAIM) to write on, unless
 * 'readonly'.  -EBUSY if it is claimed already (mounted).
 */
int bdev_open(struct bdev *d, const char *name, bool readonly);
/* Claim a device opened read-only, to write on it from now on (remounting). */
int bdev_claim(struct bdev *d);
/* Transfer whole sectors (any number); 0 or -errno. */
int bdev_read(struct bdev *d, uint64_t sector, uint64_t count, void *buf);
int bdev_write(struct bdev *d, uint64_t sector, uint64_t count, const void *buf);
int bdev_sync(struct bdev *d);
/*
 * From now on, reading the 'count' sectors at 'sector' gives a copy of
 * data, not what the disk holds: what a file system mounted read-only
 * would have written, to show it without writing (a journal replayed
 * in memory).  Overlays are of one size, the first one's, and aligned
 * to it; a second of the same sectors replaces the first.  0 or -errno.
 */
int bdev_overlay(struct bdev *d, uint64_t sector, uint64_t count, const void *data);
/* Forget the overlays: what they hold is on the disk now (the journal replayed there). */
void bdev_overlay_drop(struct bdev *d);

struct buf {
	uint64_t blkno;
	void *data;
	bool dirty;
	/*
	 * The file system's: set once it has checked the block (its
	 * checksum, say), so that it need not again; cleared whenever the
	 * data comes anew from the disk (or bget zeroes it).
	 */
	bool checked;                   /* (bchecked, bset_checked) */
	/* Private to the cache. */
	bool busy;                      /* being read from the disk */
	int refs;
	struct buf *hnext, *lprev, *lnext, *anext;
};

/* Cache blocks of 'block_size' bytes (a multiple of the sector size). */
int bcache_init(struct bdev *d, unsigned block_size, unsigned nbufs);
/* Get block blkno; NULL on I/O error (errno-style code in *err if not NULL). */
struct buf *bread(uint64_t blkno, int *err);
/* Like bread, for a block about to be overwritten: a zeroed buffer, no read. */
struct buf *bget(uint64_t blkno, int *err);
void brelse(struct buf *b);
void bdirty(struct buf *b);
/* 'checked', for readers that may be several at once. */
bool bchecked(struct buf *b);
void bset_checked(struct buf *b);
/*
 * Forget the cached copies of blocks [blkno, blkno + count), dirty or
 * not: call it before writing them on the device directly.
 */
void binval(uint64_t blkno, uint64_t count);
/*
 * Byte-level access: bcache_io goes through the cache (metadata);
 * bdirect_io is for file data: it bypasses the metadata cache, reading
 * and rewriting partial sectors at the ends, and drops the metadata
 * cache's copies of what it writes, so the range must not share a cache
 * block with metadata.  It has a cache of its own instead, of the data
 * read and the whole blocks written, which stays in step with every
 * write to the device.  Both return 0 or -errno.
 */
int bcache_io(uint64_t off, void *buf, size_t len, bool write);
int bdirect_io(uint64_t off, void *buf, size_t len, bool write);

/*
 * With keep, a dirty block stays in the cache until bflush, which a file
 * system with a journal calls once the block is in the journal: the
 * cache grows instead of writing one early.
 */
void bcache_keep_dirty(bool keep);
/* The dirty blocks, in no order: the one after b (NULL: the first), or NULL. */
struct buf *bdirty_next(struct buf *b);
unsigned bdirty_count(void);

/* Write every dirty block to the device. */
int bflush(void);
/* bflush, then have the device write its own cache to the medium. */
int bsync(void);

#endif
