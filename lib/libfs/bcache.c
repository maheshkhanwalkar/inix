/*
 * Block devices and the block cache (see <inix/bcache.h>).
 *
 * The cache is a set of buffers in a hash table by block number, plus an
 * LRU list of those nobody holds: the least recently released one is
 * reused for a new block.  It is a fixed set, unless dirty blocks must
 * be kept (for a journal), when it grows as needed.
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <inix/bcache.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>

/* ------------------------------------------------------ block devices */

int bdev_open(struct bdev *d, const char *name)
{
	int h = ns_lookup(name, false);
	if (h < 0)
		return h;
	struct ipc_msg m = { .tag = BLK_INFO };
	long r = ipc_rpc(h, &m);
	if (r < 0) {
		sys_handle_close(h);
		return r;
	}
	*d = (struct bdev){ .handle = h, .sectors = m.w[1], .sector_size = m.w[2] };
	return 0;
}

static int transfer(struct bdev *d, uint64_t sector, uint64_t count, void *buf, bool write)
{
	uint64_t max = IPC_MAX_BULK / d->sector_size;

	if (sector > d->sectors || count > d->sectors - sector)
		return -EINVAL;
	if (write && d->readonly)
		return -EROFS;
	while (count > 0) {
		uint64_t n = count < max ? count : max;
		size_t bytes = n * d->sector_size;
		struct ipc_msg m = { .tag = write ? BLK_WRITE : BLK_READ, .w = { sector, n } };
		if (write) {
			m.sbuf = buf;
			m.slen = bytes;
		} else {
			m.rbuf = buf;
			m.rmax = bytes;
		}
		long r = ipc_rpc(d->handle, &m);
		if (r == 0 && !write && m.rlen != bytes)
			r = -EIO;
		if (r < 0)
			return r;
		sector += n;
		count -= n;
		buf = (char *)buf + bytes;
	}
	return 0;
}

int bdev_read(struct bdev *d, uint64_t sector, uint64_t count, void *buf)
{
	return transfer(d, sector, count, buf, false);
}

int bdev_write(struct bdev *d, uint64_t sector, uint64_t count, const void *buf)
{
	return transfer(d, sector, count, (void *)buf, true);
}

int bdev_sync(struct bdev *d)
{
	struct ipc_msg m = { .tag = BLK_SYNC };
	return ipc_rpc(d->handle, &m);
}

/* -------------------------------------------------------------- cache */

#define MAX_SECTOR_SIZE 4096

static struct bdev *dev;
static unsigned bsize, spb;             /* block size, sectors per block */
static struct buf *bufs, *all;          /* all: every buffer, through anext */
static unsigned nbuckets;
static bool keep_dirty;
static struct buf **hash;
static struct buf lru;                  /* list head: lru.lnext is the oldest */

static struct buf **bucket(uint64_t blkno)
{
	return &hash[(blkno * 0x9e3779b97f4a7c15ull >> 32) % nbuckets];
}

static void lru_remove(struct buf *b)
{
	b->lprev->lnext = b->lnext;
	b->lnext->lprev = b->lprev;
}

static void lru_append(struct buf *b)
{
	b->lprev = lru.lprev;
	b->lnext = &lru;
	lru.lprev->lnext = b;
	lru.lprev = b;
}

static void hash_remove(struct buf *b)
{
	for (struct buf **p = bucket(b->blkno); *p; p = &(*p)->hnext) {
		if (*p == b) {
			*p = b->hnext;
			return;
		}
	}
}

int bcache_init(struct bdev *d, unsigned block_size, unsigned nbufs)
{
	if (block_size % d->sector_size)
		return -EINVAL;
	dev = d;
	bsize = block_size;
	spb = block_size / d->sector_size;
	nbuckets = nbufs;
	bufs = calloc(nbufs, sizeof(*bufs));
	hash = calloc(nbuckets, sizeof(*hash));
	char *data = malloc((size_t)nbufs * block_size);
	if (!bufs || !hash || !data)
		return -ENOMEM;
	lru.lnext = lru.lprev = &lru;
	for (unsigned i = 0; i < nbufs; i++) {
		bufs[i].blkno = UINT64_MAX;     /* holds nothing */
		bufs[i].data = data + (size_t)i * block_size;
		bufs[i].anext = all;
		all = &bufs[i];
		lru_append(&bufs[i]);
	}
	return 0;
}

void bcache_keep_dirty(bool keep)
{
	keep_dirty = keep;
}

/* One more buffer, when all are held or kept dirty. */
static struct buf *new_buf(void)
{
	struct buf *b = calloc(1, sizeof(*b));
	if (!b || !(b->data = malloc(bsize))) {
		free(b);
		return NULL;
	}
	b->blkno = UINT64_MAX;
	b->anext = all;
	all = b;
	return b;
}

static int write_buf(struct buf *b)
{
	int r = bdev_write(dev, b->blkno * spb, spb, b->data);
	if (r == 0)
		b->dirty = false;
	return r;
}

static struct buf *getblk(uint64_t blkno, bool read, int *err)
{
	int r = 0;
	struct buf *b;

	for (b = *bucket(blkno); b; b = b->hnext) {
		if (b->blkno == blkno) {
			if (b->refs++ == 0)
				lru_remove(b);
			if (!read) {
				memset(b->data, 0, bsize);
				b->checked = false;
			}
			return b;
		}
	}

	/* Reuse the oldest free buffer (not a dirty one being kept), or make one. */
	for (b = lru.lnext; b != &lru; b = b->lnext)
		if (b->refs == 0 && !(keep_dirty && b->dirty))
			break;
	if (b == &lru) {
		if (!keep_dirty) {
			r = -ENOBUFS;   /* every buffer is held: a file system bug */
			goto fail;
		}
		if (!(b = new_buf())) {
			r = -ENOMEM;
			goto fail;
		}
	} else {
		if (b->dirty && (r = write_buf(b)) < 0)
			goto fail;
		lru_remove(b);
		if (b->blkno != UINT64_MAX)
			hash_remove(b);
	}
	b->blkno = UINT64_MAX;
	if (read && (r = bdev_read(dev, blkno * spb, spb, b->data)) < 0) {
		lru_append(b);
		goto fail;
	}
	if (!read)
		memset(b->data, 0, bsize);
	b->checked = false;
	b->blkno = blkno;
	b->refs = 1;
	b->hnext = *bucket(blkno);
	*bucket(blkno) = b;
	return b;
fail:
	if (err)
		*err = r;
	return NULL;
}

struct buf *bread(uint64_t blkno, int *err)
{
	return getblk(blkno, true, err);
}

struct buf *bget(uint64_t blkno, int *err)
{
	return getblk(blkno, false, err);
}

void brelse(struct buf *b)
{
	if (--b->refs == 0)
		lru_append(b);
}

void binval(uint64_t blkno, uint64_t count)
{
	if (!bufs)
		return;
	for (uint64_t i = 0; i < count; i++) {
		for (struct buf *b = *bucket(blkno + i); b; b = b->hnext) {
			if (b->blkno == blkno + i && b->refs == 0) {
				hash_remove(b);
				b->blkno = UINT64_MAX;
				b->dirty = false;
				break;
			}
		}
	}
}

void bdirty(struct buf *b)
{
	b->dirty = true;
}

int bcache_io(uint64_t off, void *buf, size_t len, bool write)
{
	char *p = buf;
	int err = -EIO;

	while (len > 0) {
		unsigned in = off % bsize;
		size_t n = bsize - in < len ? bsize - in : len;
		struct buf *b = bread(off / bsize, &err);
		if (!b)
			return err;
		if (write) {
			memcpy((char *)b->data + in, p, n);
			bdirty(b);
		} else {
			memcpy(p, (char *)b->data + in, n);
		}
		brelse(b);
		off += n;
		p += n;
		len -= n;
	}
	return 0;
}

int bdirect_io(uint64_t off, void *buf, size_t len, bool write)
{
	static char tmp[IPC_MAX_BULK + 2 * MAX_SECTOR_SIZE];
	unsigned ss = dev->sector_size;
	char *p = buf;
	int r;

	if (ss > MAX_SECTOR_SIZE)
		return -EINVAL;
	while (len > 0) {
		/* At most a buffer's worth of whole sectors at a time. */
		uint64_t first = off / ss;
		unsigned head = off % ss;
		size_t n = len < IPC_MAX_BULK - head ? len : IPC_MAX_BULK - head;
		uint64_t count = (head + n + ss - 1) / ss;

		if (!write) {
			if ((r = bdev_read(dev, first, count, tmp)) < 0)
				return r;
			memcpy(p, tmp + head, n);
		} else {
			if (head && (r = bdev_read(dev, first, 1, tmp)) < 0)
				return r;
			if ((head + n) % ss && (count > 1 || !head) &&
			    (r = bdev_read(dev, first + count - 1, 1, tmp + (count - 1) * ss)) < 0)
				return r;
			memcpy(tmp + head, p, n);
			/* Cached copies of these sectors' blocks are now stale. */
			uint64_t b0 = first * ss / bsize, b1 = ((first + count) * ss + bsize - 1) / bsize;
			binval(b0, b1 - b0);
			if ((r = bdev_write(dev, first, count, tmp)) < 0)
				return r;
		}
		off += n;
		p += n;
		len -= n;
	}
	return 0;
}

int bflush(void)
{
	int err = 0;

	for (struct buf *b = all; b; b = b->anext) {
		if (b->dirty) {
			int r = write_buf(b);
			if (r < 0)
				err = r;
		}
	}
	return err;
}

struct buf *bdirty_next(struct buf *b)
{
	for (b = b ? b->anext : all; b; b = b->anext)
		if (b->dirty)
			return b;
	return NULL;
}

int bsync(void)
{
	if (!dev)
		return 0;               /* no cache: not a disk file system */
	int err = bflush();
	return err ? err : bdev_sync(dev);
}
