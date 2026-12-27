/*
 * nvme: the NVM Express disk driver.
 *
 * It finds NVMe controllers on the PCI bus, resets and enables each
 * with an admin queue pair and one I/O queue pair, and serves each of
 * its namespaces and their partitions as block devices (libblk):
 * blk/nvme0n1, blk/nvme0n1p1, ...  Then it announces itself, so whoever
 * started it knows the disks are there.
 *
 * Requests are served one at a time, each as one command.  All
 * transfers go through the controller's 64 KiB DMA buffer, described to
 * it by a fixed list of its pages (PRPs); with one controller, that is
 * also where write data is received and read data is replied from.
 * Completion is signalled by an MSI (or MSI-X's first vector), shared
 * by both queues, delivered as a notification on an endpoint of its
 * own; without either the driver polls.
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
#include "nvme.h"

#define PAGE        4096
#define QSIZE       64                  /* entries per queue (at most) */
#define MAX_NS      16                  /* namespaces served per controller */
#define TIMEOUT_NS  10000000000ull      /* 10 s for any command */

struct queue {
	unsigned qid, size;
	struct nvme_cmd *sq;
	volatile struct nvme_cpl *cq;
	uint64_t sq_phys, cq_phys;
	unsigned sq_tail, cq_head;
	unsigned phase;                 /* of the completions not seen yet */
};

struct ctrl {
	struct pci_dev pci;
	volatile uint8_t *regs;
	unsigned dstrd;                 /* doorbell stride, bytes */
	int irq_ep;                     /* interrupt notifications; -1: poll */
	struct queue admin, io;
	uint16_t cid;                   /* the last command id */
	uint8_t *buf;                   /* DMA buffer for its transfers */
	uint64_t buf_phys;
	uint64_t *prps;                 /* the buffer's pages after the first */
	uint64_t prps_phys;
	unsigned max_bytes;             /* the most one command moves */
	bool vwc;                       /* a volatile write cache, to flush */
	char model[41];
};

struct ns {
	struct blk_disk disk;           /* (first: a disk is its namespace) */
	struct ctrl *c;
	uint32_t nsid;
};

static struct ctrl *ctrls[4];           /* (the first few: see main) */
static int nctrls;

static inline uint32_t rd(struct ctrl *c, unsigned reg)
{
	return *(volatile uint32_t *)(c->regs + reg);
}

static inline void wr(struct ctrl *c, unsigned reg, uint32_t v)
{
	*(volatile uint32_t *)(c->regs + reg) = v;
}

/* 64-bit registers, as two halves (not every bus does 8 byte accesses). */
static uint64_t rd64(struct ctrl *c, unsigned reg)
{
	return rd(c, reg) | (uint64_t)rd(c, reg + 4) << 32;
}

static void wr64(struct ctrl *c, unsigned reg, uint64_t v)
{
	wr(c, reg, (uint32_t)v);
	wr(c, reg + 4, v >> 32);
}

/* Wait until CSTS.RDY is 'ready'; false on timeout or fatal status. */
static bool wait_ready(struct ctrl *c, bool ready, uint64_t ns)
{
	uint64_t end = sys_clock() + ns;
	for (;;) {
		uint32_t csts = rd(c, NVME_CSTS);
		if (csts == 0xffffffff || (csts & CSTS_CFS))
			return false;
		if (!!(csts & CSTS_RDY) == ready)
			return true;
		if (sys_clock() > end)
			return false;
		sys_yield();
	}
}

/* ---------------------------------------------------------- commands */

/*
 * Submit a command on queue q and wait for its completion.  Returns 0,
 * or -EIO if it failed or did not complete in time.
 */
static int command(struct ctrl *c, struct queue *q, struct nvme_cmd *cmd)
{
	cmd->cid = ++c->cid;
	q->sq[q->sq_tail] = *cmd;
	q->sq_tail = (q->sq_tail + 1) % q->size;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);        /* the entry before the doorbell */
	wr(c, NVME_DOORBELL + 2 * q->qid * c->dstrd, q->sq_tail);

	uint64_t end = sys_clock() + TIMEOUT_NS;
	for (;;) {
		volatile struct nvme_cpl *cpl = &q->cq[q->cq_head];
		if ((cpl->status & 1) == q->phase) {
			__atomic_thread_fence(__ATOMIC_ACQUIRE); /* the entry after its phase */
			uint16_t cid = cpl->cid, status = cpl->status >> 1;
			if (++q->cq_head == q->size) {
				q->cq_head = 0;
				q->phase ^= 1;
			}
			wr(c, NVME_DOORBELL + (2 * q->qid + 1) * c->dstrd, q->cq_head);
			if (cid == cmd->cid)
				return status ? -EIO : 0;
			continue;                       /* one we gave up on */
		}
		if (sys_clock() > end)
			return -EIO;
		if (c->irq_ep >= 0) {
			/* Any interrupt (or a stale one) wakes us; then look again. */
			struct ipc_msg m = { 0 };
			ipc_recv_until(c->irq_ep, end, &m);
		} else {
			sys_yield();
		}
	}
}

/* Point a command's PRPs at the first 'bytes' of the DMA buffer. */
static void set_prps(struct ctrl *c, struct nvme_cmd *cmd, size_t bytes)
{
	cmd->prp1 = c->buf_phys;
	if (bytes > 2 * PAGE)
		cmd->prp2 = c->prps_phys;               /* a list of the rest */
	else if (bytes > PAGE)
		cmd->prp2 = c->buf_phys + PAGE;
}

/* An admin Identify, into the DMA buffer. */
static int identify(struct ctrl *c, unsigned cns, uint32_t nsid)
{
	struct nvme_cmd cmd = { .opcode = ADM_IDENTIFY, .nsid = nsid, .cdw10 = cns };
	set_prps(c, &cmd, PAGE);
	return command(c, &c->admin, &cmd);
}

/* (libblk's) */
static int ns_transfer(struct blk_disk *d, uint64_t lba, unsigned count, bool write)
{
	struct ns *n = (struct ns *)d;
	struct nvme_cmd cmd = {
		.opcode = write ? NVM_WRITE : NVM_READ, .nsid = n->nsid,
		.cdw10 = (uint32_t)lba, .cdw11 = lba >> 32, .cdw12 = count - 1,
	};
	set_prps(n->c, &cmd, (size_t)count * d->sector_size);
	return command(n->c, &n->c->io, &cmd);
}

static int ns_flush(struct blk_disk *d)
{
	struct ns *n = (struct ns *)d;
	if (!n->c->vwc)
		return 0;
	struct nvme_cmd cmd = { .opcode = NVM_FLUSH, .nsid = n->nsid };
	return command(n->c, &n->c->io, &cmd);
}

/* ------------------------------------------------------------- setup */

/* A queue pair's memory: a page for each (QSIZE entries fit in one). */
static bool queue_alloc(struct ctrl *c, struct queue *q, unsigned qid, unsigned size)
{
	q->qid = qid;
	q->size = size;
	q->phase = 1;                           /* the controller writes 1s first */
	q->sq = pci_dma_alloc(&c->pci, PAGE, &q->sq_phys);
	q->cq = pci_dma_alloc(&c->pci, PAGE, &q->cq_phys);
	return q->sq && q->cq;
}

/*
 * Reset the controller (firmware may have left it running) and enable
 * it with the admin queues.  CAP.TO says how long it may take.
 */
static bool ctrl_enable(struct ctrl *c, uint64_t cap)
{
	uint64_t timeout = (CAP_TO(cap) + 1) * 500000000ull;

	if (rd(c, NVME_CC) & CC_EN)
		wr(c, NVME_CC, rd(c, NVME_CC) & ~CC_EN);
	if (!wait_ready(c, false, timeout))
		return false;

	wr(c, NVME_AQA, (c->admin.size - 1) << 16 | (c->admin.size - 1));
	wr64(c, NVME_ASQ, c->admin.sq_phys);
	wr64(c, NVME_ACQ, c->admin.cq_phys);
	wr(c, NVME_CC, CC_EN | CC_CSS_NVM | CC_MPS_4K | CC_IOSQES | CC_IOCQES);
	return wait_ready(c, true, timeout);
}

/* The I/O queue pair, its completions on interrupt vector 0. */
static bool create_io_queues(struct ctrl *c)
{
	struct queue *q = &c->io;
	struct nvme_cmd cq = {
		.opcode = ADM_CREATE_CQ, .prp1 = q->cq_phys,
		.cdw10 = (q->size - 1) << 16 | q->qid, .cdw11 = CQ_IEN | Q_PC,
	};
	struct nvme_cmd sq = {
		.opcode = ADM_CREATE_SQ, .prp1 = q->sq_phys,
		.cdw10 = (q->size - 1) << 16 | q->qid, .cdw11 = q->qid << 16 | Q_PC,
	};
	return command(c, &c->admin, &cq) == 0 && command(c, &c->admin, &sq) == 0;
}

/* The model number, without its padding. */
static void get_model(struct ctrl *c)
{
	memcpy(c->model, c->buf + IDC_MN, 40);
	c->model[40] = '\0';
	for (int i = 39; i >= 0 && c->model[i] == ' '; i--)
		c->model[i] = '\0';
}

/* Serve namespace nsid (from Identify namespace, in the buffer) if it can be. */
static void add_namespace(struct ctrl *c, int index, uint32_t nsid)
{
	if (identify(c, CNS_NS, nsid) < 0)
		return;
	uint64_t nsze;
	uint32_t lbaf;
	memcpy(&nsze, c->buf + IDN_NSZE, 8);
	memcpy(&lbaf, c->buf + IDN_LBAF + 4 * (c->buf[IDN_FLBAS] & 0xf), 4);
	unsigned shift = LBAF_LBADS(lbaf);
	if (nsze == 0)
		return;                                 /* not attached */
	if (LBAF_MS(lbaf) || shift < 9 || shift > 16) {
		syslog(LOG_WARNING, "nvme%dn%u: block format not supported", index, nsid);
		return;
	}

	struct ns *n = calloc(1, sizeof(*n));
	if (!n)
		return;
	n->c = c;
	n->nsid = nsid;
	n->disk = (struct blk_disk){
		.sectors = nsze, .sector_size = 1u << shift, .buf = c->buf,
		.max_sectors = c->max_bytes >> shift,
		.transfer = ns_transfer, .flush = ns_flush,
	};
	snprintf(n->disk.desc, sizeof(n->disk.desc), "%s", c->model);

	char name[16];
	snprintf(name, sizeof(name), "nvme%dn%u", index, nsid);
	syslog(LOG_INFO, "%s: %s, %llu MiB (%u byte blocks)", name, c->model,
	       (unsigned long long)(nsze << shift >> 20), 1u << shift);
	blk_add_disk(&n->disk, name);
}

/*
 * The namespaces: their ids from the active namespace list (NVMe 1.1),
 * or else the first ones there may be.
 */
static void add_namespaces(struct ctrl *c, int index, uint32_t nn)
{
	uint32_t ids[MAX_NS];
	int n = 0;

	if (identify(c, CNS_NS_LIST, 0) == 0) {
		const uint32_t *list = (const uint32_t *)c->buf;
		while (n < MAX_NS && list[n])
			ids[n] = list[n], n++;
	} else {
		while (n < MAX_NS && (uint32_t)n < nn)
			ids[n] = n + 1, n++;
	}
	for (int i = 0; i < n; i++)
		add_namespace(c, index, ids[i]);
}

static void ctrl_init(struct pci_dev *dev)
{
	struct ctrl *c = calloc(1, sizeof(*c));
	if (!c || !(c->regs = pci_map_bar(dev, 0, MAP_UNCACHED, NULL))) {
		pci_release(dev);
		free(c);
		return;
	}
	c->pci = *dev;
	int index = nctrls;

	uint64_t cap = rd64(c, NVME_CAP);
	if (!CAP_CSS_NVM(cap) || CAP_MPSMIN(cap) != 0) {
		syslog(LOG_ERR, "nvme%d: not supported (CAP %#llx)", index, (unsigned long long)cap);
		goto fail;
	}
	c->dstrd = 4u << CAP_DSTRD(cap);
	unsigned size = CAP_MQES(cap) + 1 < QSIZE ? CAP_MQES(cap) + 1 : QSIZE;

	/*
	 * The DMA buffer and its page list: PRP2 of a transfer of more than
	 * two pages points at the list, which holds the pages from the second.
	 */
	c->buf = pci_dma_alloc(&c->pci, BLK_BUF_SIZE, &c->buf_phys);
	c->prps = pci_dma_alloc(&c->pci, PAGE, &c->prps_phys);
	if (!c->buf || !c->prps || !queue_alloc(c, &c->admin, 0, size) ||
	    !queue_alloc(c, &c->io, 1, size)) {
		syslog(LOG_ERR, "nvme%d: no DMA memory", index);
		goto fail;
	}
	for (unsigned i = 1; i < BLK_BUF_SIZE / PAGE; i++)
		c->prps[i - 1] = c->buf_phys + i * PAGE;

	pci_write16(dev, PCI_COMMAND,
		    pci_read16(dev, PCI_COMMAND) | PCI_CMD_MEMORY | PCI_CMD_MASTER);
	c->irq_ep = sys_endpoint_create();
	if (c->irq_ep < 0 || pci_enable_msi(dev, c->irq_ep, 1) < 0) {
		if (c->irq_ep >= 0)
			sys_handle_close(c->irq_ep);
		c->irq_ep = -1;
		syslog(LOG_WARNING, "nvme%d: no MSI, polling", index);
	}

	if (!ctrl_enable(c, cap)) {
		syslog(LOG_ERR, "nvme%d: the controller does not come up", index);
		goto fail;
	}
	if (identify(c, CNS_CTRL, 0) < 0 || !create_io_queues(c)) {
		syslog(LOG_ERR, "nvme%d: the controller does not answer", index);
		goto fail;
	}
	get_model(c);
	uint8_t mdts = c->buf[IDC_MDTS];
	uint32_t nn;
	memcpy(&nn, c->buf + IDC_NN, 4);
	c->vwc = c->buf[IDC_VWC] & 1;
	c->max_bytes = BLK_BUF_SIZE;
	if (mdts && mdts < 5 && (PAGE << mdts) < BLK_BUF_SIZE)
		c->max_bytes = PAGE << mdts;

	if (nctrls < (int)(sizeof(ctrls) / sizeof(ctrls[0])))
		ctrls[nctrls] = c;
	nctrls++;
	add_namespaces(c, index, nn);
	return;
fail:
	/* (Its DMA memory stays: the controller may still own it.) */
	wr(c, NVME_CC, rd(c, NVME_CC) & ~CC_EN);
	pci_release(&c->pci);
	free(c);
}

int main(void)
{
	static uint8_t buf[BLK_BUF_SIZE];
	struct pci_dev dev = { 0 };
	int ep = sys_endpoint_create();

	openlog(NULL, 0, LOG_KERN);
	if (ep < 0)
		return 1;

	/* Mass storage (1), non-volatile memory (8), NVMe (2). */
	while (pci_find_class(1, 8, 2, &dev))
		ctrl_init(&dev);

	/*
	 * Requests come into the controller's own DMA buffer, where there is
	 * one controller, so writes go to the disk without a copy; with
	 * more, into ours, and are copied.
	 */
	return blk_serve(ep, nctrls == 1 ? ctrls[0]->buf : buf) < 0;
}
