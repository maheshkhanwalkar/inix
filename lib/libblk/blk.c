/*
 * Block devices for disk drivers (see <inix/blkdev.h>): a table of
 * devices, each a whole disk or a partition (a range of one), and the
 * block protocol on them.  Requests are served one at a time, through
 * the disk's DMA buffer, from which reads are replied directly.
 *
 * The disk holding the partition the loader came from (the kernel says
 * which, by its GPT GUID) is also blk/boot, and its partitions
 * blk/bootp1, ..., whatever controller it is on.
 *
 * Each device is a file as well (FILE_READ, FILE_WRITE, FILE_STAT,
 * FILE_SYNC), in bytes at any offset, so that programs can open
 * /srv/blk/<name> and use read, write and lseek on it (dd, mkfs, fsck).
 * A write that covers part of a sector reads the sector first.
 *
 * Whoever writes a file system claims its device (BLK_CLAIM): a file
 * system server mounting it writable, mkfs, fsck repairing it.  A
 * claim is a handle of its own, with a watched badge, which lasts until
 * its holder closes it or dies.  While it does, the device and every
 * device overlapping it (the disk a partition is on, the partitions of
 * a disk, and the same disk under its blk/boot name) may not be
 * claimed again, nor written through any other handle: so a file
 * system is never mounted twice, and never written under a server's
 * feet.  Reading is always allowed.
 *
 * A disk's partition table is read when the driver adds it, and again
 * when asked (BLK_RESCAN, as gpt does after changing it), so long as
 * nothing on the disk is claimed: a partition still there keeps its
 * name, and takes its new place and size; a new one gets a name (and
 * its blk/boot one); one gone is left with no sectors, and its name
 * fails every request (the name service keeps names while their server
 * lives), so lsblk leaves it out.  A read-only mount does not claim its
 * device, so it is not stopped: its partition moves under it.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <inix/blkdev.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include "part.h"

#define MAX_DEVICES 64
#define MAX_PARTS   16
#define MAX_CLAIMS  64
#define BADGE_CLAIM 0x10000             /* + the claim's slot: a claim's badge */

struct blkdev {
	struct blk_disk *disk;
	uint64_t start, count;          /* sectors (count 0: a partition gone) */
	char name[20];
	char alias[20];                 /* (the boot disk's) */
	char desc[64];
};

static struct blkdev devices[MAX_DEVICES];
static int ndevices;

/* Claims: the device each is of (-1: free). */
static int claims[MAX_CLAIMS];

/* A write's data, while the disk's buffer is read into for a partial sector. */
static uint8_t write_data[BLK_BUF_SIZE];

static int blk_ep = -1;

/* Its names in the name service, once we serve (blk_serve registers the first ones). */
static void register_device(int i)
{
	const char *names[] = { devices[i].name, devices[i].alias };
	for (int j = 0; j < 2 && names[j][0]; j++) {
		char name[32];
		snprintf(name, sizeof(name), "blk/%s", names[j]);
		int h = sys_handle_dup(blk_ep, i + 2);
		if (h >= 0) {
			ns_register(name, h);
			sys_handle_close(h);
		}
	}
}

static struct blkdev *add_device(struct blk_disk *d, uint64_t start, uint64_t count,
				 const char *name, const char *desc)
{
	if (ndevices == MAX_DEVICES)
		return NULL;
	struct blkdev *b = &devices[ndevices++];
	b->disk = d;
	b->start = start;
	b->count = count;
	snprintf(b->name, sizeof(b->name), "%s", name);
	snprintf(b->desc, sizeof(b->desc), "%s", desc);
	return b;
}

static struct blkdev *find_device(struct blk_disk *d, const char *name)
{
	for (int i = 0; i < ndevices; i++)
		if (devices[i].disk == d && !strcmp(devices[i].name, name))
			return &devices[i];
	return NULL;
}

/* The boot partition's GUID, from the kernel, or zero. */
static const uint8_t *boot_part(void)
{
	static struct sys_bootinfo bi;
	static bool done;
	if (!done) {
		done = true;
		if (sys_bootinfo(&bi) < 0)
			memset(bi.boot_part, 0, sizeof(bi.boot_part));
	}
	return bi.boot_part;
}

static int read_sector(void *ctx, uint64_t lba, void *buf)
{
	struct blk_disk *d = ctx;
	if (d->transfer(d, lba, 1, false) < 0)
		return -EIO;
	memcpy(buf, d->buf, d->sector_size);
	return 0;
}

/*
 * Read disk b's partition table into the devices: those of its
 * partitions there already updated, new ones added (named, once we
 * serve), those gone left with no sectors.  Returns how many there
 * are, and whether the one the loader came from is among them.
 */
static int scan_parts(struct blkdev *disk, bool *boot)
{
	static const uint8_t zero[16];
	struct blk_disk *d = disk->disk;
	struct partition parts[MAX_PARTS];
	bool seen[MAX_DEVICES] = { false };
	char pname[24];

	*boot = false;
	int n = part_scan(read_sector, d, d->sector_size, parts, MAX_PARTS);
	for (int i = 0; i < n; i++) {
		if (parts[i].start + parts[i].count > d->sectors)
			continue;                       /* beyond the disk */
		snprintf(pname, sizeof(pname), "%sp%d", disk->name, i + 1);
		struct blkdev *b = find_device(d, pname);
		if (b) {
			b->start = parts[i].start;
			b->count = parts[i].count;
			snprintf(b->desc, sizeof(b->desc), "%s", parts[i].type);
		} else if ((b = add_device(d, parts[i].start, parts[i].count, pname,
					   parts[i].type))) {
			if (disk->alias[0])
				snprintf(b->alias, sizeof(b->alias), "%sp%d", disk->alias, i + 1);
			if (blk_ep >= 0)
				register_device(b - devices);
		}
		if (b)
			seen[b - devices] = true;
		if (memcmp(boot_part(), zero, 16) && !memcmp(parts[i].guid, boot_part(), 16))
			*boot = true;
	}
	for (int i = 0; i < ndevices; i++)
		if (devices[i].disk == d && &devices[i] != disk && !seen[i])
			devices[i].count = 0;
	return n;
}

int blk_add_disk(struct blk_disk *d, const char *name)
{
	if (d->sector_size < 512 || d->sector_size > BLK_BUF_SIZE)
		return -EINVAL;
	if (!d->max_sectors || d->max_sectors > BLK_BUF_SIZE / d->sector_size)
		d->max_sectors = BLK_BUF_SIZE / d->sector_size;
	int first = ndevices;
	struct blkdev *disk = add_device(d, 0, d->sectors, name, d->desc);
	if (!disk)
		return -ENOSPC;

	bool boot;
	int n = scan_parts(disk, &boot);
	/* The first boot disk found keeps the names. */
	static bool have_boot;
	if (boot && !have_boot) {
		have_boot = true;
		for (int i = first; i < ndevices; i++) {
			const char *p = devices[i].name + strlen(name);
			snprintf(devices[i].alias, sizeof(devices[i].alias), "boot%s", p);
		}
	}
	return n;
}

/*
 * Raw disks get round every file permission, so only root may read or
 * write them (file system servers run as root).  Anyone may look.
 */
static bool caller_is_root(uint64_t token)
{
	struct cred cr;
	return sys_ipc_cred(token, &cr) >= 0 && cred_is_root(&cr);
}

/*
 * FILE_READ: from byte off, as much of len as one transfer covers (a
 * shorter read than asked, which readers go on from).
 */
static long file_read(struct blkdev *b, uint64_t off, uint64_t len, struct ipc_msg *m)
{
	struct blk_disk *d = b->disk;
	uint64_t ss = d->sector_size, size = b->count * ss;
	if (off >= size || len == 0) {
		m->slen = 0;                    /* (the end of the device) */
		return 0;
	}
	uint64_t skip = off % ss, room = d->max_sectors * ss - skip;
	if (len > room)
		len = room;
	if (len > size - off)
		len = size - off;
	uint64_t count = (skip + len + ss - 1) / ss;
	if (d->transfer(d, b->start + off / ss, count, false) < 0)
		return -EIO;
	m->sbuf = d->buf + skip;
	m->slen = len;
	return 0;
}

/* FILE_WRITE: len bytes at off, in as many transfers as it takes; returns the bytes written. */
static long file_write(struct blkdev *b, uint64_t off, const uint8_t *data, uint64_t len)
{
	struct blk_disk *d = b->disk;
	uint64_t ss = d->sector_size, size = b->count * ss;
	if (off == (uint64_t)-1 || off >= size)
		return len ? -ENOSPC : 0;
	if (len > size - off)
		len = size - off;               /* (what fits; the next write fails) */
	if (data == d->buf) {
		memcpy(write_data, data, len);  /* (it is about to be read into) */
		data = write_data;
	}
	uint64_t done = 0;
	while (done < len) {
		uint64_t pos = off + done, skip = pos % ss;
		uint64_t n = len - done, room = d->max_sectors * ss - skip;
		if (n > room)
			n = room;
		uint64_t count = (skip + n + ss - 1) / ss, lba = b->start + pos / ss;
		/* Part of a sector: the rest of it as it is on the disk. */
		if ((skip || n % ss) && d->transfer(d, lba, count, false) < 0)
			return -EIO;
		memcpy(d->buf + skip, data + done, n);
		if (d->transfer(d, lba, count, true) < 0) {
			if (!done)
				return -EIO;
			break;                  /* (what was written, then the error) */
		}
		done += n;
	}
	return done;
}

static long file_stat(struct blkdev *b, struct ipc_msg *m)
{
	static struct io_stat st;
	memset(&st, 0, sizeof(st));
	st.ino = b - devices + 1;
	st.mode = S_IFBLK | 0600;
	st.nlink = 1;
	st.size = b->count * b->disk->sector_size;
	st.blksize = b->disk->sector_size;
	st.blocks = st.size / 512;
	m->sbuf = &st;
	m->slen = sizeof(st);
	return 0;
}

/* Whether two devices share sectors (a disk and its partitions do). */
static bool overlap(int a, int b)
{
	const struct blkdev *x = &devices[a], *y = &devices[b];
	return x->disk == y->disk && x->start < y->start + y->count &&
	       y->start < x->start + x->count;
}

/* Whether a claim other than 'mine' (-1: none) covers sectors of device i. */
static bool claimed(int i, int mine)
{
	for (int c = 0; c < MAX_CLAIMS; c++)
		if (c != mine && claims[c] >= 0 && overlap(claims[c], i))
			return true;
	return false;
}

/* BLK_CLAIM: a handle to device i, with a watched badge. */
static long claim(int i, struct ipc_msg *m)
{
	if (claimed(i, -1))
		return -EBUSY;
	for (int c = 0; c < MAX_CLAIMS; c++) {
		if (claims[c] >= 0)
			continue;
		int h = sys_handle_dup_watched(blk_ep, BADGE_CLAIM + c);
		if (h < 0)
			return h;
		claims[c] = i;
		m->tag = IPC_TAG_HANDLE;
		m->w[3] = h;
		return 0;
	}
	return -EBUSY;
}

/* Claims whose handles are all closed (IPC_NOTIFY_RELEASED). */
static void released(void)
{
	uint64_t badge;
	while (sys_badge_released(blk_ep, &badge) == 0)
		if (badge >= BADGE_CLAIM && badge - BADGE_CLAIM < MAX_CLAIMS)
			claims[badge - BADGE_CLAIM] = -1;
}

/* A request on device b, through claim 'mine' (-1: not a claim). */
static long blk_request(struct blkdev *b, int mine, const struct ipc_msg *req, const void *buf,
			struct ipc_msg *m)
{
	struct blk_disk *d = b->disk;
	uint64_t lba = req->w[0], count = req->w[1];
	unsigned label = IPC_LABEL(req->tag);

	if (b->count == 0 && label != FILE_CLOSE)
		return -ENXIO;                  /* (a partition gone) */
	if ((label == BLK_WRITE || label == FILE_WRITE) && claimed(b - devices, mine))
		return -EBUSY;
	switch (label) {
	case BLK_INFO:
		m->w[1] = b->count;
		m->w[2] = d->sector_size;
		m->sbuf = b->desc;
		m->slen = strlen(b->desc);
		return 0;
	case BLK_READ:
	case BLK_WRITE: {
		bool write = IPC_LABEL(req->tag) == BLK_WRITE;
		if (count == 0 || count > d->max_sectors || lba >= b->count ||
		    count > b->count - lba)
			return -EINVAL;
		if (write && req->rlen != count * d->sector_size)
			return -EINVAL;
		if (write && buf != d->buf)
			memcpy(d->buf, buf, req->rlen);
		if (d->transfer(d, b->start + lba, count, write) < 0)
			return -EIO;
		if (!write) {
			m->sbuf = d->buf;
			m->slen = count * d->sector_size;
		}
		return 0;
	}
	case BLK_SYNC:
	case FILE_SYNC:
		return d->flush ? d->flush(d) : 0;
	case FILE_READ:
		return file_read(b, req->w[0], req->w[1], m);
	case FILE_WRITE:
		return file_write(b, req->w[0], buf, req->rlen);
	case FILE_STAT:
		return file_stat(b, m);
	case BLK_CLAIM:
		return claim(b - devices, m);
	case BLK_RESCAN: {
		bool boot;
		if (b->start != 0 || b->count != d->sectors)
			return -EINVAL;         /* (a partition) */
		if (claimed(b - devices, -1))
			return -EBUSY;
		int n = scan_parts(b, &boot);
		return n < 0 ? n : 0;
	}
	case FILE_CLOSE:
		return 0;
	case FILE_IOCTL:
		return -ENOTTY;
	default:
		return -ENOSYS;
	}
}

/*
 * Requests on a disk or partition: the badge is 2 + its index, or a
 * claim's (BADGE_CLAIM + its slot).
 */
static long request(struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	int i, mine = -1;
	if (IPC_LABEL(req->tag) == IPC_LABEL_NOTIFY) {
		if (req->w[0] & IPC_NOTIFY_RELEASED)
			released();
		return 0;
	}
	if (req->badge >= BADGE_CLAIM && req->badge - BADGE_CLAIM < MAX_CLAIMS &&
	    claims[req->badge - BADGE_CLAIM] >= 0) {
		mine = req->badge - BADGE_CLAIM;
		i = claims[mine];
	} else if (req->badge >= 2 && req->badge - 2 < (uint64_t)ndevices) {
		i = req->badge - 2;
	} else {
		return -EBADF;
	}
	unsigned label = IPC_LABEL(req->tag);
	if (label != BLK_INFO && label != FILE_STAT && label != FILE_CLOSE &&
	    !caller_is_root(req->token))
		return -EPERM;
	return blk_request(&devices[i], mine, req, buf, reply);
}

int blk_serve(int ep, void *rbuf)
{
	if (ndevices == 0)
		return -ENODEV;
	blk_ep = ep;
	for (int c = 0; c < MAX_CLAIMS; c++)
		claims[c] = -1;
	for (int i = 0; i < ndevices; i++)
		register_device(i);
	if (server_announce(ep) < 0)
		return -EIO;
	server_run(ep, rbuf, BLK_BUF_SIZE, request);
	return 0;
}
