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
 * happens without a journal (whose dirty blocks stay) and is rare;
 * bflush writes without it, each buffer held meanwhile, so that readers
 * go on beside a commit (see <inix/fs.h>, sync_prepare).  What a buffer
 * holds is the file system's to keep consistent: only modifying
 * requests change blocks, and they run alone.
 *
 * File data has a cache of its own (below), so that a big file read
 * again and again (the compiler, at each run) comes from memory.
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
#include <sys/sysinfo.h>

/* ------------------------------------------------------ block devices */

int bdev_open(struct bdev *d, const char *name, bool readonly)
{
	if (strncmp(name, "/srv/", 5) == 0)
		name += 5;                      /* (/srv shows the name service) */
	int h = ns_lookup(name, false);
	if (h < 0)
		return h;
	if (!readonly) {
		int c = blk_claim(h);
		sys_handle_close(h);
		if (c < 0)
			return c;
		h = c;
	}
	struct ipc_msg m = { .tag = BLK_INFO };
	long r = ipc_rpc(h, &m);
	if (r < 0) {
		sys_handle_close(h);
		return r;
	}
	*d = (struct bdev){ .handle = h, .sectors = m.w[1], .sector_size = m.w[2] };
	return 0;
}

int bdev_claim(struct bdev *d)
{
	int c = blk_claim(d->handle);
	if (c < 0)
		return c;
	sys_handle_close(d->handle);
	d->handle = c;
	d->readonly = false;
	return 0;
}

static void data_written(struct bdev *d, uint64_t off, const char *src, size_t len, bool ok,
			 bool add);

/*
 * Overlays (bdev_overlay): blocks of 'span' sectors, in a hash table by
 * their number (sector / span), each with the data reads give instead
 * of the disk's.
 */
struct ovl_blk {
	uint64_t blk;
	struct ovl_blk *next;
	char data[];
};

struct bdev_overlay {
	uint64_t span;                  /* sectors in a block */
	size_t nbuckets;
	struct ovl_blk *buckets[];
};

#define OVL_BUCKETS 1024

static struct ovl_blk **ovl_bucket(struct bdev_overlay *o, uint64_t blk)
{
	return &o->buckets[(blk * 0x9e3779b97f4a7c15ull >> 32) % o->nbuckets];
}

int bdev_overlay(struct bdev *d, uint64_t sector, uint64_t count, const void *data)
{
	struct bdev_overlay *o = d->overlay;
	if (!o) {
		if (!count || !(o = calloc(1, sizeof(*o) + OVL_BUCKETS * sizeof(o->buckets[0]))))
			return count ? -ENOMEM : -EINVAL;
		o->span = count;
		o->nbuckets = OVL_BUCKETS;
		d->overlay = o;
	}
	if (count != o->span || sector % o->span || sector > d->sectors ||
	    count > d->sectors - sector)
		return -EINVAL;
	size_t bytes = count * d->sector_size;
	uint64_t blk = sector / o->span;
	struct ovl_blk *b = *ovl_bucket(o, blk);
	while (b && b->blk != blk)
		b = b->next;
	if (!b) {
		if (!(b = malloc(sizeof(*b) + bytes)))
			return -ENOMEM;
		b->blk = blk;
		b->next = *ovl_bucket(o, blk);
		*ovl_bucket(o, blk) = b;
	}
	memcpy(b->data, data, bytes);
	return 0;
}

void bdev_overlay_drop(struct bdev *d)
{
	struct bdev_overlay *o = d->overlay;
	if (!o)
		return;
	for (size_t i = 0; i < o->nbuckets; i++) {
		for (struct ovl_blk *b = o->buckets[i], *next; b; b = next) {
			next = b->next;
			free(b);
		}
	}
	free(o);
	d->overlay = NULL;
}

/* n sectors at 'sector' were read into buf: put the overlays over them. */
static void overlay_read(struct bdev *d, uint64_t sector, uint64_t n, char *buf)
{
	struct bdev_overlay *o = d->overlay;
	unsigned ss = d->sector_size;
	for (uint64_t blk = sector / o->span; blk * o->span < sector + n; blk++) {
		struct ovl_blk *b = *ovl_bucket(o, blk);
		while (b && b->blk != blk)
			b = b->next;
		if (!b)
			continue;
		/* The part of the block within what was read. */
		uint64_t s0 = blk * o->span, s1 = s0 + o->span;
		uint64_t from = s0 > sector ? s0 : sector, to = s1 < sector + n ? s1 : sector + n;
		memcpy(buf + (from - sector) * ss, b->data + (from - s0) * ss, (to - from) * ss);
	}
}

/*
 * Move sectors, in pieces of at most IPC_MAX_BULK.  Whatever is written
 * goes into cached copies of the file data too (add: whole blocks not
 * cached yet join the cache), so that the cache never disagrees with
 * the disk, whoever writes.
 */
static int transfer(struct bdev *d, uint64_t sector, uint64_t count, void *buf, bool write,
		    bool add)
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
		if (r == 0 && !write && d->overlay)
			overlay_read(d, sector, n, buf);
		if (write)
			data_written(d, sector * d->sector_size, buf, bytes, r == 0, add);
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
	return transfer(d, sector, count, buf, false, false);
}

int bdev_write(struct bdev *d, uint64_t sector, uint64_t count, const void *buf)
{
	return transfer(d, sector, count, (void *)buf, true, false);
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

static void data_init(void);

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
	data_init();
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

/* ---------------------------------------------------- file data cache */

/*
 * The file data bdirect_io reads, and the whole blocks it writes, are
 * kept in blocks of the cache's size, by their number on the disk, the
 * least recently used going first.  Every write to the device passes
 * its data on to the copies here (transfer), so they are never stale,
 * whatever wrote the blocks (the block cache, a journal) and whatever
 * the blocks have since become.
 *
 * The blocks' contents are in a discardable memory object (see
 * <sys/memobj.h>), each in a slot of whole pages: memory the kernel
 * takes back, a page at a time, when it runs out.  So the cache may
 * grow to half of the machine's memory, and take what nothing else is
 * using; a block whose page was taken is found missing when it is next
 * read or updated (ENOENT), forgotten, and read again from the disk.
 * Here are only the table and the list, in which a block keeps its slot
 * for good.
 *
 * Readers may be several at once; data_lock covers the table, the list
 * and the copying in and out of the slots.
 */
struct dblk {
	uint64_t blkno;
	size_t slot;                    /* where in the object its contents are */
	struct dblk *hnext, *lprev, *lnext;
};

#define DPAGE 4096                      /* (the slots' unit) */

static pthread_mutex_t data_lock = PTHREAD_MUTEX_INITIALIZER;
static struct dblk **dhash;
static struct dblk dlru;                /* list head: dlru.lnext is the oldest */
static size_t dbuckets, dcount, dmax;   /* dmax 0: no cache */
static size_t dslot;                    /* bytes of the object a block takes */
static int dobj;                        /* the object */

static void data_init(void)
{
	struct sys_sysinfo si;

	if (bsize > IPC_MAX_BULK || sys_sysinfo(&si) < 0)
		return;
	dslot = (bsize + DPAGE - 1) / DPAGE * DPAGE;
	size_t size = si.mem_total / 2 < MEMOBJ_DISCARD_MAX ? si.mem_total / 2 : MEMOBJ_DISCARD_MAX;
	dmax = size / dslot;
	for (dbuckets = 64; dbuckets < dmax; dbuckets *= 2)
		;
	if (!dmax || !(dhash = calloc(dbuckets, sizeof(*dhash))) ||
	    (dobj = sys_memobj_create(dmax * dslot, MEMOBJ_DISCARDABLE)) < 0)
		dmax = 0;
	dlru.lnext = dlru.lprev = &dlru;
}

static struct dblk **dbucket(uint64_t blkno)
{
	return &dhash[(blkno * 0x9e3779b97f4a7c15ull >> 32) & (dbuckets - 1)];
}

/* (data_lock held, for these) */
static struct dblk *dlookup(uint64_t blkno)
{
	for (struct dblk *d = *dbucket(blkno); d; d = d->hnext)
		if (d->blkno == blkno)
			return d;
	return NULL;
}

/* Make d the most recently used. */
static void dtouch(struct dblk *d)
{
	d->lprev->lnext = d->lnext;
	d->lnext->lprev = d->lprev;
	d->lprev = dlru.lprev;
	d->lnext = &dlru;
	dlru.lprev->lnext = d;
	dlru.lprev = d;
}

/* A block to hold blkno (its contents for the caller to write), or NULL. */
static struct dblk *dnew(uint64_t blkno)
{
	struct dblk *d = NULL;

	if (dcount < dmax && (d = malloc(sizeof(*d)))) {
		d->slot = dcount++;
		d->lprev = d->lnext = d;        /* (for dtouch) */
	} else if (dlru.lnext != &dlru) {
		d = dlru.lnext;                 /* the oldest */
		for (struct dblk **p = dbucket(d->blkno); *p; p = &(*p)->hnext) {
			if (*p == d) {
				*p = d->hnext;
				break;
			}
		}
	} else {
		return NULL;
	}
	d->blkno = blkno;
	d->hnext = *dbucket(blkno);
	*dbucket(blkno) = d;
	dtouch(d);
	return d;
}

/* Forget a block (taken back, or its write failed: the disk's is unknown). */
static void ddrop(struct dblk *d)
{
	for (struct dblk **p = dbucket(d->blkno); *p; p = &(*p)->hnext) {
		if (*p == d) {
			*p = d->hnext;
			break;
		}
	}
	/* The oldest, for reuse, holding nothing. */
	d->blkno = UINT64_MAX;
	d->lprev->lnext = d->lnext;
	d->lnext->lprev = d->lprev;
	d->lnext = dlru.lnext;
	d->lprev = &dlru;
	dlru.lnext->lprev = d;
	dlru.lnext = d;
}

/* Copy n bytes at in out of the block: false if its pages were taken back. */
static bool dget(struct dblk *d, unsigned in, void *p, size_t n)
{
	return sys_memobj_read(dobj, (uint64_t)d->slot * dslot + in, p, n) == 0;
}

/*
 * Copy n bytes at in into the block, all of it (whole: pages taken back
 * are given new ones), or a part (false if its pages were taken back).
 * The block is forgotten if that fails.
 */
static void dput(struct dblk *d, unsigned in, const void *p, size_t n, bool whole)
{
	if (sys_memobj_write(dobj, (uint64_t)d->slot * dslot + in, p, n, whole ? MEMOBJ_FILL : 0))
		ddrop(d);
}

/* len bytes at device offset off were written (ok) or may have been. */
static void data_written(struct bdev *d, uint64_t off, const char *src, size_t len, bool ok,
			 bool add)
{
	if (!dmax || d != dev)
		return;
	pthread_mutex_lock(&data_lock);
	while (len > 0) {
		uint64_t blkno = off / bsize;
		unsigned in = off % bsize;
		size_t n = bsize - in < len ? bsize - in : len;
		struct dblk *c = dlookup(blkno);

		if (c && !ok)
			ddrop(c);
		else if (c || (add && ok && n == bsize && (c = dnew(blkno))))
			dput(c, in, src, n, n == bsize);
		off += n;
		src += n;
		len -= n;
	}
	pthread_mutex_unlock(&data_lock);
}

/* A buffer for a transfer and its partial sectors (each thread's). */
static char *thread_tmp(void)
{
	static __thread char *tmp;
	if (!tmp)
		tmp = malloc(IPC_MAX_BULK + 2 * MAX_SECTOR_SIZE);
	return tmp;
}

/* Read file data through the cache: whole blocks from the device. */
static int data_read(uint64_t off, char *p, size_t len)
{
	uint64_t nblocks = dev->sectors / spb;
	char *tmp = thread_tmp();
	int r;

	if (!tmp)
		return -ENOMEM;
	while (len > 0) {
		uint64_t blkno = off / bsize;
		unsigned in = off % bsize;
		size_t n = bsize - in < len ? bsize - in : len;

		if (blkno >= nblocks)
			return -EINVAL;
		pthread_mutex_lock(&data_lock);
		struct dblk *c = dlookup(blkno);
		if (c && dget(c, in, p, n)) {
			dtouch(c);
			pthread_mutex_unlock(&data_lock);
			off += n;
			p += n;
			len -= n;
			continue;
		}
		if (c)
			ddrop(c);               /* (taken back) */
		/* The blocks wanted that are not here, as many as a transfer moves. */
		uint64_t want = (in + len + bsize - 1) / bsize, k = 1;
		if (want > IPC_MAX_BULK / bsize)
			want = IPC_MAX_BULK / bsize;
		if (want > nblocks - blkno)
			want = nblocks - blkno;
		while (k < want && !dlookup(blkno + k))
			k++;
		pthread_mutex_unlock(&data_lock);

		if ((r = transfer(dev, blkno * spb, k * spb, tmp, false, false)) < 0)
			return r;
		pthread_mutex_lock(&data_lock);
		for (uint64_t i = 0; i < k; i++) {
			/* (Another reader may have brought it in meanwhile.) */
			if (!dlookup(blkno + i) && (c = dnew(blkno + i)))
				dput(c, 0, tmp + i * bsize, bsize, true);
		}
		pthread_mutex_unlock(&data_lock);
		n = k * bsize - in < len ? k * bsize - in : len;
		memcpy(p, tmp + in, n);
		off += n;
		p += n;
		len -= n;
	}
	return 0;
}

/* (Each thread's: the file system's readers may be several.) */
int bdirect_io(uint64_t off, void *buf, size_t len, bool write)
{
	unsigned ss = dev->sector_size;
	char *tmp = thread_tmp();
	char *p = buf;
	int r;

	if (ss > MAX_SECTOR_SIZE)
		return -EINVAL;
	if (!tmp)
		return -ENOMEM;
	if (!write && dmax)
		return data_read(off, buf, len);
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
			if ((r = transfer(dev, first, count, tmp, true, true)) < 0)
				return r;
		}
		off += n;
		p += n;
		len -= n;
	}
	return 0;
}

/*
 * Write every dirty buffer.  (By modifying requests and commits, which
 * no modifying request runs beside: readers may.)  Each is held while
 * it is written without the lock, so that it stays that block; 'all'
 * only ever grows at its head, so the walk goes on from it.
 */
int bflush(void)
{
	int err = 0;

	pthread_mutex_lock(&cache_lock);
	for (struct buf *b = all; b; b = b->anext) {
		if (!b->dirty)
			continue;
		if (b->refs++ == 0)
			lru_remove(b);
		pthread_mutex_unlock(&cache_lock);
		int r = bdev_write(dev, b->blkno * spb, spb, b->data);
		pthread_mutex_lock(&cache_lock);
		if (r == 0)
			b->dirty = false;
		else
			err = r;
		if (--b->refs == 0)
			lru_append(b);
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
