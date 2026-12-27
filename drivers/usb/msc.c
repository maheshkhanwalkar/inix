/*
 * msc: USB disks (mass storage), served by libblk as blk/usb0, ...
 *
 * The bulk-only transport (BOT): a command block wrapper (CBW) out,
 * the data in or out, a status wrapper (CSW) in, on two bulk
 * endpoints.  The commands are SCSI's: INQUIRY, TEST UNIT READY (and
 * REQUEST SENSE when it fails), READ CAPACITY, READ, WRITE and
 * SYNCHRONIZE CACHE, (10) or (16) as the disk's size needs.  A stall
 * clears the endpoint's halt; a CSW that makes no sense resets the
 * device (reset recovery).  Each logical unit with a medium is a disk.
 *
 * Disks are served from the main thread (blk_serve): their transfers
 * take usb_lock, as everything else does.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <inix/blkdev.h>
#include <inix/server.h>
#include <inix/sys.h>
#include "usb.h"

#define MAX_DISKS       8
#define MAX_LUNS        4
#define SUBCLASS_SCSI   6
#define PROTOCOL_BOT    0x50
#define REQ_GET_MAX_LUN 0xfe
#define REQ_BOT_RESET   0xff
#define CBW_SIG         0x43425355      /* "USBC" */
#define CSW_SIG         0x53425355      /* "USBS" */
#define CSW_PHASE_ERROR 2
#define CMD_TIMEOUT     20000000000ull  /* 20 s: slow sticks, big writes */
#define READY_TIMEOUT   5000000000ull

struct cbw {
	uint32_t sig, tag, length;
	uint8_t flags, lun, cblen, cb[16];
} __attribute__((packed));

struct csw {
	uint32_t sig, tag, residue;
	uint8_t status;
} __attribute__((packed));

struct disk {
	struct blk_disk disk;           /* (first: a disk is its blk_disk) */
	struct usb_dev *dev;
	uint8_t intf, in, out, lun;
	uint32_t tag;
	uint8_t *io;                    /* a page for CBW, CSW and small replies */
	uint64_t io_phys;
	uint64_t buf_phys;
};

static struct disk *disks[MAX_DISKS];
static int ndisks;

bool msc_probe(struct usb_dev *dev, const struct usb_interface_desc *intf)
{
	(void)dev;
	return intf->bInterfaceClass == CLASS_MASS_STORAGE &&
	       intf->bInterfaceSubClass == SUBCLASS_SCSI &&
	       intf->bInterfaceProtocol == PROTOCOL_BOT;
}

static uint32_t be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

static void put_be32(uint8_t *p, uint32_t v)
{
	p[0] = v >> 24, p[1] = v >> 16, p[2] = v >> 8, p[3] = v;
}

static void put_be64(uint8_t *p, uint64_t v)
{
	put_be32(p, v >> 32);
	put_be32(p + 4, (uint32_t)v);
}

/* Reset recovery: the device's reset, then both endpoints' halts. */
static void reset_recovery(struct disk *d)
{
	usb_control(d->dev, RT_CLASS | RT_INTERFACE, REQ_BOT_RESET, 0, d->intf, NULL, 0);
	usb_clear_halt(d->dev, d->in);
	usb_clear_halt(d->dev, d->out);
}

/*
 * One SCSI command, with len bytes of data at phys, in (from the disk)
 * or out; 0, -EIO if the command failed, or another -errno.
 */
static int scsi(struct disk *d, const uint8_t *cb, unsigned cblen, bool in, uint64_t phys,
		uint32_t len)
{
	if (d->dev->gone)
		return -ENODEV;
	struct cbw *w = (struct cbw *)d->io;
	memset(w, 0, sizeof(*w));
	w->sig = CBW_SIG;
	w->tag = ++d->tag;
	w->length = len;
	w->flags = in ? 0x80 : 0;
	w->lun = d->lun;
	w->cblen = cblen;
	memcpy(w->cb, cb, cblen);
	int r = usb_bulk(d->dev, d->out, d->io_phys, sizeof(*w), CMD_TIMEOUT);
	if (r < 0) {
		if (r != -ENODEV)
			reset_recovery(d);
		return r;
	}
	if (len) {
		r = usb_bulk(d->dev, in ? d->in : d->out, phys, len, CMD_TIMEOUT);
		if (r == -EPIPE)
			usb_clear_halt(d->dev, in ? d->in : d->out);
		else if (r < 0) {
			if (r != -ENODEV)
				reset_recovery(d);
			return r;
		}
	}
	uint64_t csw_phys = d->io_phys + 64;
	struct csw *s = (struct csw *)(d->io + 64);
	r = usb_bulk(d->dev, d->in, csw_phys, sizeof(*s), CMD_TIMEOUT);
	if (r == -EPIPE) {
		usb_clear_halt(d->dev, d->in);
		r = usb_bulk(d->dev, d->in, csw_phys, sizeof(*s), CMD_TIMEOUT);
	}
	if (r < (int)sizeof(*s) || s->sig != CSW_SIG || s->tag != w->tag ||
	    s->status == CSW_PHASE_ERROR) {
		if (r != -ENODEV)
			reset_recovery(d);
		return r < 0 ? r : -EIO;
	}
	return s->status == 0 ? 0 : -EIO;
}

/* A small command whose reply goes in d->io + 128 (up to 256 bytes). */
static int scsi_small(struct disk *d, const uint8_t *cb, unsigned cblen, uint32_t len)
{
	memset(d->io + 128, 0, len);
	return scsi(d, cb, cblen, true, d->io_phys + 128, len);
}

/* Wait for the medium (a stick may take a moment); false if there is none. */
static bool unit_ready(struct disk *d)
{
	uint64_t end = sys_clock() + READY_TIMEOUT;
	for (;;) {
		static const uint8_t tur[6] = { 0x00 };
		if (scsi(d, tur, 6, false, 0, 0) == 0)
			return true;
		if (d->dev->gone || sys_clock() > end)
			return false;
		static const uint8_t sense[6] = { 0x03, 0, 0, 0, 18, 0 };
		scsi_small(d, sense, 6, 18);    /* (and clears a unit attention) */
		usb_sleep(100);
	}
}

/* (libblk's) */
static int disk_transfer(struct blk_disk *bd, uint64_t lba, unsigned count, bool write)
{
	struct disk *d = (struct disk *)bd;
	uint8_t cb[16] = { 0 };
	unsigned len;
	if (lba + count <= 0xffffffffull && count <= 0xffff) {
		cb[0] = write ? 0x2a : 0x28;            /* WRITE(10), READ(10) */
		put_be32(cb + 2, (uint32_t)lba);
		cb[7] = count >> 8, cb[8] = count;
		len = 10;
	} else {
		cb[0] = write ? 0x8a : 0x88;            /* WRITE(16), READ(16) */
		put_be64(cb + 2, lba);
		put_be32(cb + 10, count);
		len = 16;
	}
	pthread_mutex_lock(&usb_lock);
	int r = scsi(d, cb, len, !write, d->buf_phys, count * bd->sector_size);
	if (r < 0 && r != -ENODEV)
		r = scsi(d, cb, len, !write, d->buf_phys, count * bd->sector_size);
	pthread_mutex_unlock(&usb_lock);
	return r < 0 ? -EIO : 0;
}

static int disk_flush(struct blk_disk *bd)
{
	struct disk *d = (struct disk *)bd;
	static const uint8_t sync[10] = { 0x35 };       /* SYNCHRONIZE CACHE(10) */
	pthread_mutex_lock(&usb_lock);
	int r = scsi(d, sync, 10, false, 0, 0);
	pthread_mutex_unlock(&usb_lock);
	return r == -ENODEV ? -EIO : 0;                 /* (not every disk has one) */
}

/* Logical unit lun, if it has a medium: a disk. */
static void add_lun(struct usb_dev *dev, const struct usb_interface_desc *intf, uint8_t in,
		    uint8_t out, uint8_t lun)
{
	if (ndisks == MAX_DISKS)
		return;
	struct disk *d = calloc(1, sizeof(*d));
	if (!d)
		return;
	*d = (struct disk){ .dev = dev, .intf = intf->bInterfaceNumber, .in = in, .out = out,
			    .lun = lun };
	d->io = xhci_dma(dev->hc, 4096, &d->io_phys);
	if (!d->io)
		goto fail;

	/* What it is: a disk (direct access), or one written in blocks. */
	static const uint8_t inquiry[6] = { 0x12, 0, 0, 0, 36, 0 };
	if (scsi_small(d, inquiry, 6, 36) < 0)
		goto fail;
	const uint8_t *q = d->io + 128;
	unsigned type = q[0] & 0x1f;
	if (type != 0x00 && type != 0x0e)
		goto fail;                              /* (not a disk: a CD, ...) */
	char desc[26];
	snprintf(desc, sizeof(desc), "%.8s %.16s", q + 8, q + 16);
	for (int i = strlen(desc) - 1; i >= 0 && desc[i] == ' '; i--)
		desc[i] = '\0';

	if (!unit_ready(d)) {
		syslog(LOG_NOTICE, "%s: %s: no medium", dev->name, desc);
		goto fail;
	}
	static const uint8_t cap10[10] = { 0x25 };
	if (scsi_small(d, cap10, 10, 8) < 0)
		goto fail;
	uint64_t last = be32(d->io + 128);
	uint32_t size = be32(d->io + 132);
	if (last == 0xffffffff) {
		static const uint8_t cap16[16] = { 0x9e, 0x10, [13] = 32 };
		if (scsi_small(d, cap16, 16, 32) < 0)
			goto fail;
		last = (uint64_t)be32(d->io + 128) << 32 | be32(d->io + 132);
		size = be32(d->io + 136);
	}
	if (size < 512 || size > 4096 || (size & (size - 1))) {
		syslog(LOG_WARNING, "%s: %s: %u byte blocks: not supported", dev->name, desc, size);
		goto fail;
	}

	d->disk = (struct blk_disk){
		.sectors = last + 1, .sector_size = size, .transfer = disk_transfer,
		.flush = disk_flush,
	};
	d->disk.buf = xhci_dma(dev->hc, BLK_BUF_SIZE, &d->buf_phys);
	if (!d->disk.buf)
		goto fail;
	snprintf(d->disk.desc, sizeof(d->disk.desc), "%s", desc);
	char name[16];
	snprintf(name, sizeof(name), "usb%d", ndisks);
	syslog(LOG_INFO, "%s: %s: %s, %llu MiB (%u byte blocks)", dev->name, name, desc,
	       (unsigned long long)((last + 1) * size >> 20), size);
	disks[ndisks++] = d;
	/* (libblk reads the partition table: our lock is the main thread's.) */
	pthread_mutex_unlock(&usb_lock);
	blk_add_disk(&d->disk, name);
	pthread_mutex_lock(&usb_lock);
	return;
fail:
	free(d);                                        /* (its DMA memory stays) */
}

int msc_attach(struct usb_dev *dev, const struct usb_interface_desc *intf,
	       const struct usb_endpoint_desc *in, const struct usb_endpoint_desc *out)
{
	if (usb_started) {
		syslog(LOG_NOTICE, "%s: a disk plugged in after the start: not served (yet)",
		       dev->name);
		return -EBUSY;
	}
	/* Its logical units (a device without more stalls the request). */
	uint8_t max = 0;
	if (usb_control(dev, RT_IN | RT_CLASS | RT_INTERFACE, REQ_GET_MAX_LUN, 0,
			intf->bInterfaceNumber, &max, 1) < 1)
		max = 0;
	if (max >= MAX_LUNS)
		max = MAX_LUNS - 1;
	for (unsigned lun = 0; lun <= max; lun++)
		add_lun(dev, intf, in->bEndpointAddress, out->bEndpointAddress, lun);
	return 0;
}

/*
 * Serve the disks found at the start, from this thread, and announce;
 * with none, only announce, and stay (for the keyboards and mice).
 */
int msc_serve(int ep)
{
	static uint8_t buf[BLK_BUF_SIZE];
	if (ndisks > 0)
		return blk_serve(ep, ndisks == 1 ? disks[0]->disk.buf : buf) < 0;
	if (server_announce(ep) < 0)
		return 1;
	for (;;)
		sys_sleep(3600 * 1000000000ull);
}
