/*
 * Block devices and the block cache (see <inix/bcache.h>).
 *
 * The cache is a set of buffers in a hash table by block number, plus an
 * LRU list of those nobody holds: the least recently released one is
 * reused for a new block.  It is a fixed set, unless dirty blocks must
 * be kept (for a journal), when it grows as needed.
 *
 * Threads.  A file system may read with several threads at once (see
 * <inix/fs.h>), so the table, the list and each buffer's reference
 * count, dirty bit and number are under cache_lock.  A buffer being
 * filled from the disk is in the table already, held and marked busy:
 * a thread wanting the same block waits for it rather than reading it
 * again, and those wanting others are not held up by the read.  Writing
 * a dirty buffer out to reuse it is done with the lock held, which only
 * happens without a journal (whose dirty blocks stay) and is rare.
 * What a buffer holds is the file system's to keep consistent: only
 * modifying requests change blocks, and they run alone.
 */
#include <errno.h>
#include <pthread.h>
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
static pthread_mutex_t cache_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t filled = PTHREAD_COND_INITIALIZER;  /* a busy buffer is not */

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

static struct buf *lookup(uint64_t blkno)
{
	for (struct buf *b = *bucket(blkno); b; b = b->hnext)
		if (b->blkno == blkno)
			return b;
	return NULL;
}

/* (cache_lock held) */
static struct buf *getblk_locked(uint64_t blkno, bool read, int *err)
{
	int r = 0;
	struct buf *b;

	while ((b = lookup(blkno))) {
		if (b->busy) {
			pthread_cond_wait(&filled, &cache_lock);
			continue;               /* (it may have failed and gone) */
		}
		if (b->refs++ == 0)
			lru_remove(b);
		if (!read) {
			memset(b->data, 0, bsize);
			b->checked = false;
		}
		return b;
	}

	/*
	 * Reuse the oldest free buffer (not a dirty one being kept), or
	 * make one: dirty blocks may be kept, and readers at once may hold
	 * every buffer between them.
	 */
	for (b = lru.lnext; b != &lru; b = b->lnext)
		if (b->refs == 0 && !(keep_dirty && b->dirty))
			break;
	if (b == &lru) {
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
	b->checked = false;
	b->blkno = blkno;
	b->refs = 1;
	b->hnext = *bucket(blkno);
	*bucket(blkno) = b;
	if (!read) {
		memset(b->data, 0, bsize);
		return b;
	}
	/* Read it without the lock, others waiting for this block only. */
	b->busy = true;
	pthread_mutex_unlock(&cache_lock);
	r = bdev_read(dev, blkno * spb, spb, b->data);
	pthread_mutex_lock(&cache_lock);
	b->busy = false;
	pthread_cond_broadcast(&filled);
	if (r == 0)
		return b;
	hash_remove(b);
	b->blkno = UINT64_MAX;
	b->refs = 0;
	lru_append(b);
fail:
	if (err)
		*err = r;
	return NULL;
}

static struct buf *getblk(uint64_t blkno, bool read, int *err)
{
	pthread_mutex_lock(&cache_lock);
	struct buf *b = getblk_locked(blkno, read, err);
	pthread_mutex_unlock(&cache_lock);
	return b;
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
	pthread_mutex_lock(&cache_lock);
	if (--b->refs == 0)
		lru_append(b);
	pthread_mutex_unlock(&cache_lock);
}

static void binval_locked(uint64_t blkno, uint64_t count)
{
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

void binval(uint64_t blkno, uint64_t count)
{
	if (!bufs)
		return;
	pthread_mutex_lock(&cache_lock);
	binval_locked(blkno, count);
	pthread_mutex_unlock(&cache_lock);
}

void bdirty(struct buf *b)
{
	pthread_mutex_lock(&cache_lock);
	b->dirty = true;
	pthread_mutex_unlock(&cache_lock);
}

bool bchecked(struct buf *b)
{
	return __atomic_load_n(&b->checked, __ATOMIC_ACQUIRE);
}

void bset_checked(struct buf *b)
{
	__atomic_store_n(&b->checked, true, __ATOMIC_RELEASE);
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

/* (Each thread's: the file system's readers may be several.) */
int bdirect_io(uint64_t off, void *buf, size_t len, bool write)
{
	static __thread char *tmp;
	unsigned ss = dev->sector_size;
	char *p = buf;
	int r;

	if (ss > MAX_SECTOR_SIZE)
		return -EINVAL;
	if (!tmp && !(tmp = malloc(IPC_MAX_BULK + 2 * MAX_SECTOR_SIZE)))
		return -ENOMEM;
	while (len > 0) {
		/* At most a buffer's worth of whole sectors at a time. */
		uint64_t first = off / ss;
		unsigned head = off % ss;
		size_t n = len < IPC_MAX_BULK - head ? len : IPC_MAX_BULK - head;
		uint64_t count = (head + n + ss - 1) / ss;

		if (!write && !head && n == count * ss) {
			if ((r = bdev_read(dev, first, count, p)) < 0)     /* whole sectors */
				return r;
		} else if (!write) {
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

/* (Called by modifying requests and commits, which run alone.) */
int bflush(void)
{
	int err = 0;

	pthread_mutex_lock(&cache_lock);
	for (struct buf *b = all; b; b = b->anext) {
		if (b->dirty) {
			int r = write_buf(b);
			if (r < 0)
				err = r;
		}
	}
	pthread_mutex_unlock(&cache_lock);
	return err;
}

struct buf *bdirty_next(struct buf *b)
{
	pthread_mutex_lock(&cache_lock);
	for (b = b ? b->anext : all; b; b = b->anext)
		if (b->dirty)
			break;
	pthread_mutex_unlock(&cache_lock);
	return b;
}

unsigned bdirty_count(void)
{
	unsigned n = 0;
	pthread_mutex_lock(&cache_lock);
	for (struct buf *b = all; b; b = b->anext)
		n += b->dirty;
	pthread_mutex_unlock(&cache_lock);
	return n;
}

int bsync(void)
{
	if (!dev)
		return 0;               /* no cache: not a disk file system */
	int err = bflush();
	return err ? err : bdev_sync(dev);
}
