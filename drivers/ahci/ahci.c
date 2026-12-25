/*
 * ahci: the SATA disk driver.
 *
 * It finds AHCI controllers on the PCI bus, brings up every port with a
 * disk, and serves each disk and each of its partitions as a block
 * device, registered in the name service as blk/sd0, blk/sd0p1, ...
 * (a badge per device).  Then it announces itself, so whoever started
 * it knows the disks are there.
 *
 * Requests are served one at a time, each as one ATA command in slot 0
 * of its port.  All transfers go through one 64 KiB DMA buffer, which is
 * also where write data is received and read data is replied from, so
 * data is copied only by the IPC itself.  Completion is signalled by an
 * MSI, delivered as a notification on an endpoint of its own; without
 * MSI the driver polls.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inix/ipc.h>
#include <inix/pci.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include "ahci.h"
#include "part.h"

#define MAX_PORTS   32
#define MAX_DEVICES 64
#define MAX_PARTS   16
#define BUF_SIZE    IPC_MAX_BULK
#define TIMEOUT_NS  10000000000ull     /* 10 s for any command */

struct hba {
	struct pci_dev pci;
	volatile uint8_t *regs;
	int irq_ep;                     /* MSI notifications; -1: poll */
	bool s64a;
	uint8_t *buf;                   /* DMA buffer for its transfers */
	uint64_t buf_phys;
};

struct port {
	struct hba *hba;
	int num;
	volatile uint8_t *regs;
	struct ahci_cmd_header *cmdlist;
	struct ahci_cmd_table *table;
	uint64_t sectors;
	unsigned sector_size;
	char model[41];
};

/* A block device: a whole disk or a partition. */
struct blkdev {
	struct port *port;
	uint64_t start, count;          /* sectors */
	char name[16];
	char desc[64];
};

static struct blkdev devices[MAX_DEVICES];
static int ndevices;
static int ndisks;
static struct hba *hbas[4];             /* (the first few: see main) */
static int nhbas;

static inline uint32_t rd(volatile uint8_t *base, unsigned reg)
{
	return *(volatile uint32_t *)(base + reg);
}

static inline void wr(volatile uint8_t *base, unsigned reg, uint32_t v)
{
	*(volatile uint32_t *)(base + reg) = v;
}

/* Wait until (reg & mask) == value; false on timeout. */
static bool wait_reg(volatile uint8_t *base, unsigned reg, uint32_t mask, uint32_t value,
		     uint64_t ns)
{
	uint64_t end = sys_clock() + ns;
	while ((rd(base, reg) & mask) != value) {
		if (sys_clock() > end)
			return false;
		sys_yield();
	}
	return true;
}

/* ---------------------------------------------------------- commands */

/*
 * Run an ATA command on a port, transferring 'bytes' to or from its
 * controller's DMA buffer.  Returns 0 or -EIO.
 */
static int ata_command(struct port *p, uint8_t cmd, uint64_t lba, unsigned count,
		       size_t bytes, bool write)
{
	struct ahci_cmd_table *t = p->table;
	struct fis_h2d *fis = (struct fis_h2d *)t->cfis;

	memset(fis, 0, sizeof(*fis));
	fis->type = FIS_TYPE_H2D;
	fis->flags = 0x80;
	fis->command = cmd;
	fis->device = 0x40;                     /* LBA addressing */
	fis->lba0 = lba;
	fis->lba1 = lba >> 8;
	fis->lba2 = lba >> 16;
	fis->lba3 = lba >> 24;
	fis->lba4 = lba >> 32;
	fis->lba5 = lba >> 40;
	fis->count_lo = count;
	fis->count_hi = count >> 8;

	t->prdt[0] = (struct ahci_prd){
		.dba = (uint32_t)p->hba->buf_phys, .dbau = p->hba->buf_phys >> 32,
		.dbc = (bytes ? bytes - 1 : 0) | (1u << 31),
	};
	struct ahci_cmd_header *h = &p->cmdlist[0];
	h->flags = sizeof(struct fis_h2d) / 4 | (write ? CMDH_WRITE : 0);
	h->prdtl = bytes ? 1 : 0;
	h->prdbc = 0;

	if (!wait_reg(p->regs, PX_TFD, TFD_BSY | TFD_DRQ, 0, TIMEOUT_NS))
		return -EIO;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);      /* the table before the doorbell */
	wr(p->regs, PX_CI, 1);

	uint64_t end = sys_clock() + TIMEOUT_NS;
	for (;;) {
		uint32_t is = rd(p->regs, PX_IS);
		if (is) {
			wr(p->regs, PX_IS, is);                 /* write 1 to clear */
			wr(p->hba->regs, HBA_IS, 1u << p->num);
		}
		if (is & IS_ERRORS)
			return -EIO;
		if (!(rd(p->regs, PX_CI) & 1))
			break;
		if (sys_clock() > end)
			return -EIO;
		if (p->hba->irq_ep >= 0) {
			/* Any interrupt (or a stale one) wakes us; then look again. */
			struct ipc_msg m = { 0 };
			ipc_recv(p->hba->irq_ep, &m);
		} else {
			sys_yield();
		}
	}
	return rd(p->regs, PX_TFD) & TFD_ERR ? -EIO : 0;
}

/* Read or write 'count' sectors at 'lba' through the DMA buffer. */
static int transfer(struct port *p, uint64_t lba, unsigned count, bool write)
{
	return ata_command(p, write ? ATA_WRITE_DMA_EXT : ATA_READ_DMA_EXT, lba, count,
			   (size_t)count * p->sector_size, write);
}

/* ------------------------------------------------------------- set-up */

/* Stop the port's command engine (needed before touching its bases). */
static bool port_stop(struct port *p)
{
	wr(p->regs, PX_CMD, rd(p->regs, PX_CMD) & ~CMD_ST);
	if (!wait_reg(p->regs, PX_CMD, CMD_CR, 0, 500000000))
		return false;
	wr(p->regs, PX_CMD, rd(p->regs, PX_CMD) & ~CMD_FRE);
	return wait_reg(p->regs, PX_CMD, CMD_FR, 0, 500000000);
}

/* Copy an ATA identify string (byte-swapped words), trimming spaces. */
static void ata_string(char *out, const uint16_t *words, int nwords)
{
	for (int i = 0; i < nwords; i++) {
		out[2 * i] = words[i] >> 8;
		out[2 * i + 1] = words[i];
	}
	int n = 2 * nwords;
	while (n > 0 && out[n - 1] == ' ')
		n--;
	out[n] = '\0';
}

static bool identify(struct port *p)
{
	if (ata_command(p, ATA_IDENTIFY, 0, 0, 512, false) < 0)
		return false;
	const uint16_t *id = (const uint16_t *)p->hba->buf;
	ata_string(p->model, id + 27, 20);
	if (id[83] & (1u << 10))                        /* 48-bit LBA */
		p->sectors = id[100] | (uint64_t)id[101] << 16 | (uint64_t)id[102] << 32 |
			     (uint64_t)id[103] << 48;
	else
		p->sectors = id[60] | (uint32_t)id[61] << 16;
	p->sector_size = 512;
	/* Word 106: bit 12 says words 117-118 hold the logical sector size. */
	if ((id[106] & 0xc000) == 0x4000 && (id[106] & (1u << 12)))
		p->sector_size = 2 * (id[117] | (uint32_t)id[118] << 16);
	return p->sectors && p->sector_size >= 512 && p->sector_size <= BUF_SIZE;
}

/*
 * Bring up the port's disk, if it has one.  The device's signature (a
 * disk's, or ATAPI's...) comes in its first FIS, so it is known only
 * once the port receives FISes: firmware with an AHCI driver has done
 * that already, other firmware (arm64's) leaves it to us.
 */
static struct port *port_init(struct hba *hba, int num)
{
	volatile uint8_t *regs = hba->regs + PORT_BASE(num);

	if ((rd(regs, PX_SSTS) & 0xf) != SSTS_DET_OK)
		return NULL;                    /* nothing there */

	struct port *p = calloc(1, sizeof(*p));
	uint64_t phys;
	/* One page: the command list (1 KiB), received FISes, the command table. */
	uint8_t *mem = pci_dma_alloc(&hba->pci, 4096, &phys);
	if (!p || !mem)
		goto fail;
	if (phys >> 32 && !hba->s64a)
		goto fail;
	p->hba = hba;
	p->num = num;
	p->regs = regs;
	p->cmdlist = (struct ahci_cmd_header *)mem;
	p->table = (struct ahci_cmd_table *)(mem + 0x500);
	p->cmdlist[0].ctba = (uint32_t)(phys + 0x500);
	p->cmdlist[0].ctbau = (phys + 0x500) >> 32;

	if (!port_stop(p))
		goto fail;
	wr(regs, PX_CLB, (uint32_t)phys);
	wr(regs, PX_CLBU, phys >> 32);
	wr(regs, PX_FB, (uint32_t)(phys + 0x400));
	wr(regs, PX_FBU, (phys + 0x400) >> 32);
	wr(regs, PX_SERR, 0xffffffff);
	wr(regs, PX_IS, 0xffffffff);
	wr(regs, PX_IE, IE_DHRE | IS_ERRORS);
	wr(regs, PX_CMD, rd(regs, PX_CMD) | CMD_FRE);
	wait_reg(regs, PX_TFD, TFD_BSY | TFD_DRQ, 0, TIMEOUT_NS);
	if (rd(regs, PX_SIG) != SIG_ATA) {
		port_stop(p);                   /* not a disk (its page is lost) */
		free(p);
		return NULL;
	}
	wr(regs, PX_CMD, rd(regs, PX_CMD) | CMD_ST);

	if (!identify(p))
		goto fail;
	return p;
fail:
	printf("ahci: port %d: cannot bring up the disk\n", num);
	free(p);
	return NULL;
}

static void add_device(struct port *p, uint64_t start, uint64_t count, const char *name,
		       const char *desc)
{
	if (ndevices == MAX_DEVICES)
		return;
	struct blkdev *d = &devices[ndevices++];
	d->port = p;
	d->start = start;
	d->count = count;
	snprintf(d->name, sizeof(d->name), "%s", name);
	snprintf(d->desc, sizeof(d->desc), "%s", desc);
}

static int read_sector(void *ctx, uint64_t lba, void *buf)
{
	struct port *p = ctx;
	if (transfer(p, lba, 1, false) < 0)
		return -EIO;
	memcpy(buf, p->hba->buf, p->sector_size);
	return 0;
}

/* Add a disk and its partitions as devices. */
static void add_disk(struct port *p)
{
	char name[16], pname[20], desc[64];
	struct partition parts[MAX_PARTS];

	snprintf(name, sizeof(name), "sd%d", ndisks++);
	snprintf(desc, sizeof(desc), "%s", p->model);
	add_device(p, 0, p->sectors, name, desc);
	printf("ahci: %s: %s, %llu MiB (%u byte sectors)\n", name, p->model,
	       (unsigned long long)(p->sectors * p->sector_size >> 20), p->sector_size);

	int n = part_scan(read_sector, p, p->sector_size, parts, MAX_PARTS);
	for (int i = 0; i < n; i++) {
		if (parts[i].start + parts[i].count > p->sectors)
			continue;                       /* beyond the disk */
		snprintf(pname, sizeof(pname), "%sp%d", name, i + 1);
		add_device(p, parts[i].start, parts[i].count, pname, parts[i].type);
	}
}

static void hba_init(const struct pci_dev *dev)
{
	struct hba *hba = calloc(1, sizeof(*hba));
	if (!hba || !(hba->regs = pci_map_bar(dev, 5, MAP_UNCACHED, NULL)))
		return;
	hba->pci = *dev;
	if (!(hba->buf = pci_dma_alloc(&hba->pci, BUF_SIZE, &hba->buf_phys))) {
		printf("ahci: no DMA memory\n");
		return;
	}
	pci_write16(dev, PCI_COMMAND,
		    pci_read16(dev, PCI_COMMAND) | PCI_CMD_MEMORY | PCI_CMD_MASTER);
	hba->s64a = rd(hba->regs, HBA_CAP) & CAP_S64A;
	wr(hba->regs, HBA_GHC, rd(hba->regs, HBA_GHC) | GHC_AE);

	hba->irq_ep = sys_endpoint_create();
	if (hba->irq_ep < 0 || pci_enable_msi(dev, hba->irq_ep, 1) < 0) {
		if (hba->irq_ep >= 0)
			sys_handle_close(hba->irq_ep);
		hba->irq_ep = -1;
		printf("ahci: no MSI, polling\n");
	}
	wr(hba->regs, HBA_IS, 0xffffffff);
	wr(hba->regs, HBA_GHC, rd(hba->regs, HBA_GHC) | GHC_IE);
	if (nhbas < (int)(sizeof(hbas) / sizeof(hbas[0])))
		hbas[nhbas] = hba;
	nhbas++;

	uint32_t pi = rd(hba->regs, HBA_PI);
	for (int i = 0; i < MAX_PORTS; i++) {
		if (!(pi & (1u << i)))
			continue;
		struct port *p = port_init(hba, i);
		if (p)
			add_disk(p);
	}
}

/* --------------------------------------------------------- requests */

/*
 * Raw disks get round every file permission, so only root may read or
 * write them (file system servers run as root).  Anyone may look.
 */
static bool caller_is_root(uint64_t token)
{
	struct cred cr;
	return sys_ipc_cred(token, &cr) >= 0 && cred_is_root(&cr);
}

static long blk_request(struct blkdev *d, const struct ipc_msg *req, const void *buf,
			struct ipc_msg *m)
{
	struct port *p = d->port;
	uint64_t lba = req->w[0], count = req->w[1];

	switch (IPC_LABEL(req->tag)) {
	case BLK_INFO:
		m->w[1] = d->count;
		m->w[2] = p->sector_size;
		m->sbuf = d->desc;
		m->slen = strlen(d->desc);
		return 0;
	case BLK_READ:
	case BLK_WRITE: {
		bool write = IPC_LABEL(req->tag) == BLK_WRITE;
		if (count == 0 || count > BUF_SIZE / p->sector_size || lba >= d->count ||
		    count > d->count - lba)
			return -EINVAL;
		if (write && req->rlen != count * p->sector_size)
			return -EINVAL;
		if (write && buf != p->hba->buf)
			memcpy(p->hba->buf, buf, req->rlen);
		if (transfer(p, d->start + lba, count, write) < 0)
			return -EIO;
		if (!write) {
			m->sbuf = p->hba->buf;
			m->slen = count * p->sector_size;
		}
		return 0;
	}
	case BLK_SYNC:
		return ata_command(p, ATA_FLUSH_CACHE_EXT, 0, 0, 0, false);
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

int main(void)
{
	static uint8_t buf[BUF_SIZE];
	struct pci_dev dev = { 0 };
	int ep = sys_endpoint_create();

	if (ep < 0)
		return 1;

	/* Mass storage (1), SATA (6), AHCI 1.0 (1). */
	while (pci_find_class(1, 6, 1, &dev))
		hba_init(&dev);
	if (ndevices == 0)
		return 1;

	for (int i = 0; i < ndevices; i++) {
		char name[32];
		snprintf(name, sizeof(name), "blk/%s", devices[i].name);
		int h = sys_handle_dup(ep, i + 2);
		if (h >= 0) {
			ns_register(name, h);
			sys_handle_close(h);
		}
	}
	if (server_announce(ep) < 0)
		return 1;

	/*
	 * Requests come into the controller's own DMA buffer, where there is
	 * one controller (as there mostly is), so writes go to the disk
	 * without a copy; with more, into ours, and are copied.
	 */
	server_run(ep, nhbas == 1 ? hbas[0]->buf : buf, BUF_SIZE, request);
}
