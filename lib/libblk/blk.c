/*
 * Block devices for disk drivers (see <inix/blkdev.h>): a table of
 * devices, each a whole disk or a partition (a range of one), and the
 * block protocol on them.  Requests are served one at a time, through
 * the disk's DMA buffer, from which reads are replied directly.
 *
 * The disk holding the partition the loader came from (the kernel says
 * which, by its GPT GUID) is also blk/boot, and its partitions
 * blk/bootp1, ..., whatever controller it is on.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <inix/blkdev.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include "part.h"

#define MAX_DEVICES 64
#define MAX_PARTS   16

struct blkdev {
	struct blk_disk *disk;
	uint64_t start, count;          /* sectors */
	char name[20];
	char alias[20];                 /* (the boot disk's) */
	char desc[64];
};

static struct blkdev devices[MAX_DEVICES];
static int ndevices;

static void add_device(struct blk_disk *d, uint64_t start, uint64_t count, const char *name,
		       const char *desc)
{
	if (ndevices == MAX_DEVICES)
		return;
	struct blkdev *b = &devices[ndevices++];
	b->disk = d;
	b->start = start;
	b->count = count;
	snprintf(b->name, sizeof(b->name), "%s", name);
	snprintf(b->desc, sizeof(b->desc), "%s", desc);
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

int blk_add_disk(struct blk_disk *d, const char *name)
{
	struct partition parts[MAX_PARTS];
	char pname[24];

	if (d->sector_size < 512 || d->sector_size > BLK_BUF_SIZE)
		return -EINVAL;
	if (!d->max_sectors || d->max_sectors > BLK_BUF_SIZE / d->sector_size)
		d->max_sectors = BLK_BUF_SIZE / d->sector_size;
	int first = ndevices;
	add_device(d, 0, d->sectors, name, d->desc);

	static const uint8_t zero[16];
	bool boot = false;
	int n = part_scan(read_sector, d, d->sector_size, parts, MAX_PARTS);
	for (int i = 0; i < n; i++) {
		if (parts[i].start + parts[i].count > d->sectors)
			continue;                       /* beyond the disk */
		snprintf(pname, sizeof(pname), "%sp%d", name, i + 1);
		add_device(d, parts[i].start, parts[i].count, pname, parts[i].type);
		if (memcmp(boot_part(), zero, 16) && !memcmp(parts[i].guid, boot_part(), 16))
			boot = true;
	}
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

static long blk_request(struct blkdev *b, const struct ipc_msg *req, const void *buf,
			struct ipc_msg *m)
{
	struct blk_disk *d = b->disk;
	uint64_t lba = req->w[0], count = req->w[1];

	switch (IPC_LABEL(req->tag)) {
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
		return d->flush ? d->flush(d) : 0;
	default:
		return -ENOSYS;
	}
}

/* Requests on a disk or partition: the badge is 2 + its index. */
static long request(struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	if (req->badge < 2 || req->badge - 2 >= (uint64_t)ndevices)
		return -EBADF;
	if (IPC_LABEL(req->tag) != BLK_INFO && !caller_is_root(req->token))
		return -EPERM;
	return blk_request(&devices[req->badge - 2], req, buf, reply);
}

int blk_serve(int ep, void *rbuf)
{
	if (ndevices == 0)
		return -ENODEV;
	for (int i = 0; i < ndevices; i++) {
		const char *names[] = { devices[i].name, devices[i].alias };
		for (int j = 0; j < 2 && names[j][0]; j++) {
			char name[32];
			snprintf(name, sizeof(name), "blk/%s", names[j]);
			int h = sys_handle_dup(ep, i + 2);
			if (h >= 0) {
				ns_register(name, h);
				sys_handle_close(h);
			}
		}
	}
	if (server_announce(ep) < 0)
		return -EIO;
	server_run(ep, rbuf, BLK_BUF_SIZE, request);
	return 0;
}
