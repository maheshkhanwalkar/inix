/*
 * ahci: the SATA disk driver.
 *
 * It finds AHCI controllers on the PCI bus, brings up every port with a
 * disk, and serves each disk and each of its partitions as a block
 * device (libblk), blk/sd0, blk/sd0p1, ...  Then it announces itself,
 * so whoever started it knows the disks are there.
 *
 * Requests are served one at a time, each as one ATA command in slot 0
 * of its port.  All transfers go through its controller's 64 KiB DMA
 * buffer, which (with one controller) is also where write data is
 * received and read data is replied from, so data is copied only by the
 * IPC itself.  Completion is signalled by an MSI, delivered as a
 * notification on an endpoint of its own; without MSI the driver polls.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <inix/blkdev.h>
#include <inix/ipc.h>
#include <inix/pci.h>
#include <inix/sys.h>
#include "ahci.h"

#define MAX_PORTS   32
#define BUF_SIZE    BLK_BUF_SIZE
#define TIMEOUT_NS  10000000000ull     /* 10 s for any command */
#define SLOW_NS     1000000000ull      /* a step this long is reported */
#define POLL_NS     10000000ull        /* look at a command at least this often */

struct hba {
	struct pci_dev pci;
	volatile uint8_t *regs;
	int irq_ep;                     /* MSI notifications; -1: poll */
	bool s64a;
	uint8_t *buf;                   /* DMA buffer for its transfers */
	uint64_t buf_phys;
};

struct port {
	struct blk_disk disk;           /* (first: a disk is its port) */
	struct hba *hba;
	int num;
	volatile uint8_t *regs;
	struct ahci_cmd_header *cmdlist;
	struct ahci_cmd_table *table;
	uint64_t sectors;
	unsigned sector_size;
	char model[41];
};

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

/*
 * Say what a port's registers hold, when something on it took long or
 * failed: on a real machine, without a debugger, that is what there is.
 */
static void port_report(volatile uint8_t *regs, int num, const char *what, uint64_t since)
{
	syslog(LOG_WARNING, "port %d: %s after %llu ms: TFD %#x SSTS %#x SIG %#x CMD %#x "
	       "IS %#x SERR %#x CI %#x", num, what,
	       (unsigned long long)((sys_clock() - since) / 1000000), rd(regs, PX_TFD),
	       rd(regs, PX_SSTS), rd(regs, PX_SIG), rd(regs, PX_CMD), rd(regs, PX_IS),
	       rd(regs, PX_SERR), rd(regs, PX_CI));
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

	uint64_t start = sys_clock();
	if (!wait_reg(p->regs, PX_TFD, TFD_BSY | TFD_DRQ, 0, TIMEOUT_NS)) {
		port_report(p->regs, p->num, "busy before a command", start);
		return -EIO;
	}
	__atomic_thread_fence(__ATOMIC_SEQ_CST);      /* the table before the doorbell */
	wr(p->regs, PX_CI, 1);

	uint64_t end = sys_clock() + TIMEOUT_NS;
	unsigned interrupts = 0;
	int r;
	for (;;) {
		uint32_t is = rd(p->regs, PX_IS);
		if (is) {
			wr(p->regs, PX_IS, is);                 /* write 1 to clear */
			wr(p->hba->regs, HBA_IS, 1u << p->num);
		}
		if (is & IS_ERRORS) {
			r = -EIO;
			break;
		}
		if (!(rd(p->regs, PX_CI) & 1)) {
			r = rd(p->regs, PX_TFD) & TFD_ERR ? -EIO : 0;
			break;
		}
		if (sys_clock() > end) {
			r = -ETIMEDOUT;
			break;
		}
		if (p->hba->irq_ep >= 0) {
			/*
			 * Any interrupt (or a stale one) wakes us; then look
			 * again.  And every POLL_NS anyway: an interrupt that does
			 * not come (or comes just before the command is done)
			 * then costs that, not the whole timeout.
			 */
			struct ipc_msg m = { 0 };
			uint64_t next = sys_clock() + POLL_NS;
			if (ipc_recv_until(p->hba->irq_ep, next < end ? next : end, &m) >= 0)
				interrupts++;
		} else {
			sys_yield();
		}
	}
	if (r < 0 || sys_clock() - start > SLOW_NS) {
		char what[80];
		snprintf(what, sizeof(what), "command %#x %s (%u interrupts%s)", cmd,
			 r == 0 ? "done" : r == -ETIMEDOUT ? "timed out" : "failed", interrupts,
			 p->hba->irq_ep < 0 ? ", polling" : "");
		port_report(p->regs, p->num, what, start);
	}
	return r < 0 ? -EIO : 0;
}

/* Read or write 'count' sectors at 'lba' through the DMA buffer. */
static int transfer(struct port *p, uint64_t lba, unsigned count, bool write)
{
	return ata_command(p, write ? ATA_WRITE_DMA_EXT : ATA_READ_DMA_EXT, lba, count,
			   (size_t)count * p->sector_size, write);
}

/* (libblk's) */
static int disk_transfer(struct blk_disk *d, uint64_t lba, unsigned count, bool write)
{
	return transfer((struct port *)d, lba, count, write);
}

static int disk_flush(struct blk_disk *d)
{
	return ata_command((struct port *)d, ATA_FLUSH_CACHE_EXT, 0, 0, 0, false);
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

	uint64_t start = sys_clock();
	if (!port_stop(p)) {
		port_report(regs, num, "not stopping", start);
		goto fail;
	}
	wr(regs, PX_CLB, (uint32_t)phys);
	wr(regs, PX_CLBU, phys >> 32);
	wr(regs, PX_FB, (uint32_t)(phys + 0x400));
	wr(regs, PX_FBU, (phys + 0x400) >> 32);
	wr(regs, PX_SERR, 0xffffffff);
	wr(regs, PX_IS, 0xffffffff);
	/*
	 * Interrupts for every FIS a command can end with: a DMA command
	 * ends with a register FIS, but a PIO one (IDENTIFY) with a PIO
	 * setup FIS, and a real disk sends no register FIS after it.
	 */
	wr(regs, PX_IE, IE_DHRE | IE_PSE | IE_DSE | IE_SDBE | IS_ERRORS);
	wr(regs, PX_CMD, rd(regs, PX_CMD) | CMD_FRE);
	start = sys_clock();
	if (!wait_reg(regs, PX_TFD, TFD_BSY | TFD_DRQ, 0, TIMEOUT_NS))
		port_report(regs, num, "still busy", start);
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
	syslog(LOG_ERR, "port %d: cannot bring up the disk", num);
	free(p);
	return NULL;
}

/* Serve a disk and its partitions. */
static void add_disk(struct port *p)
{
	char name[16];

	snprintf(name, sizeof(name), "sd%d", ndisks++);
	p->disk = (struct blk_disk){
		.sectors = p->sectors, .sector_size = p->sector_size, .buf = p->hba->buf,
		.transfer = disk_transfer, .flush = disk_flush,
	};
	snprintf(p->disk.desc, sizeof(p->disk.desc), "%s", p->model);
	syslog(LOG_INFO, "%s: %s, %llu MiB (%u byte sectors)", name, p->model,
	       (unsigned long long)(p->sectors * p->sector_size >> 20), p->sector_size);
	blk_add_disk(&p->disk, name);
}

static void hba_init(const struct pci_dev *dev)
{
	struct hba *hba = calloc(1, sizeof(*hba));
	if (!hba || !(hba->regs = pci_map_bar(dev, 5, MAP_UNCACHED, NULL)))
		return;
	hba->pci = *dev;
	if (!(hba->buf = pci_dma_alloc(&hba->pci, BUF_SIZE, &hba->buf_phys))) {
		syslog(LOG_ERR, "no DMA memory");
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
	}
	wr(hba->regs, HBA_IS, 0xffffffff);
	wr(hba->regs, HBA_GHC, rd(hba->regs, HBA_GHC) | GHC_IE);
	if (nhbas < (int)(sizeof(hbas) / sizeof(hbas[0])))
		hbas[nhbas] = hba;
	nhbas++;

	uint32_t pi = rd(hba->regs, HBA_PI), vs = rd(hba->regs, HBA_VS);
	/* (The version: major, minor and sub-minor digits, 1.3.1 as 0x10301.) */
	syslog(LOG_INFO, "%04x:%04x, AHCI %x.%x%s%.0x, ports %#x, CAP %#x CAP2 %#x%s",
	       dev->vendor, dev->device, vs >> 16, vs >> 8 & 0xff, vs & 0xff ? "." : "",
	       vs & 0xff, pi, rd(hba->regs, HBA_CAP),
	       rd(hba->regs, HBA_CAP2), hba->irq_ep < 0 ? ", polling" : "");
	for (int i = 0; i < MAX_PORTS; i++) {
		if (!(pi & (1u << i)))
			continue;
		struct port *p = port_init(hba, i);
		if (p)
			add_disk(p);
	}
}

int main(void)
{
	static uint8_t buf[BUF_SIZE];
	struct pci_dev dev = { 0 };
	int ep = sys_endpoint_create();

	openlog(NULL, 0, LOG_KERN);
	if (ep < 0)
		return 1;

	/* Mass storage (1), SATA (6), AHCI 1.0 (1). */
	while (pci_find_class(1, 6, 1, &dev))
		hba_init(&dev);

	/*
	 * Requests come into the controller's own DMA buffer, where there is
	 * one controller (as there mostly is), so writes go to the disk
	 * without a copy; with more, into ours, and are copied.
	 */
	return blk_serve(ep, nhbas == 1 ? hbas[0]->buf : buf) < 0;
}
