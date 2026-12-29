/*
 * AMD-Vi: AMD's IOMMU (the AMD I/O Virtualization Technology (IOMMU)
 * Specification, 48882).  See sys/dev/iommu/iommu.c for what is done
 * with it.
 *
 * The IVRS table lists the IOMMUs (IVHD blocks), each with the device
 * ids it translates for, and the ids some devices' DMA arrives with
 * (aliases, behind bridges).  IVMD blocks list memory that devices go
 * on using, which is mapped for them before translation is turned on.
 * Of the IVHD types the firmware gives, describing the same IOMMUs in
 * more or less detail, the most detailed is used.
 *
 * Each IOMMU looks a device's id up in a device table (here one, of
 * all 65536 ids, for every IOMMU: segment 0's only, as the kernel
 * reaches no other).  An entry is valid
 * and translated with no permissions until a device is given a domain:
 * its DMA is blocked.  (An entry not valid would let it through
 * untranslated.)  Its interrupts pass, untranslated: there is no
 * interrupt remapping here.
 *
 * Commands (flushing a device's entry, a domain's translations) go
 * into a ring the IOMMU reads; a completion wait has it write a word
 * of ours when all before it are done.  Faults go into an event log,
 * which iommu_poll reads.
 */
#include <sys/kernel.h>
#include <sys/kmem.h>
#include <sys/systm.h>
#include <dev/acpi/acpivar.h>
#include <dev/iommu/iommuvar.h>
#include <vm/pmap.h>
#include <vm/vm.h>
#include <vm/vm_kern.h>
#include <vm/vm_phys.h>
#include <machine/cpufunc.h>
#include <lib/libkern/libkern.h>

/* Registers. */
#define DEV_TAB_BASE    0x0000          /* the device table, and its size - 1 in pages */
#define CMD_BUF_BASE    0x0008          /* the command ring, and log2 of its entries << 56 */
#define EVT_LOG_BASE    0x0010          /* the event log, the same */
#define CONTROL         0x0018
#define  CTL_IOMMU_EN    (1ull << 0)
#define  CTL_HT_TUN_EN   (1ull << 1)
#define  CTL_EVTLOG_EN   (1ull << 2)
#define  CTL_EVTINT_EN   (1ull << 3)
#define  CTL_COMWAIT_INT (1ull << 4)
#define  CTL_INV_TIMEOUT(n) ((uint64_t)(n) << 5)    /* 4: a second */
#define  CTL_PASS_PW     (1ull << 8)
#define  CTL_RES_PASS_PW (1ull << 9)
#define  CTL_COHERENT    (1ull << 10)
#define  CTL_ISOC        (1ull << 11)
#define  CTL_CMDBUF_EN   (1ull << 12)
#define CMD_HEAD        0x2000          /* byte offsets in the ring */
#define CMD_TAIL        0x2008
#define EVT_HEAD        0x2010
#define EVT_TAIL        0x2018
#define STATUS          0x2020
#define  STS_EVT_OVERFLOW (1ull << 0)
#define REGS_SIZE       0x4000

/* Extended features (IVHD types 11h and 40h). */
#define EFR_IA          (1ull << 6)     /* INVALIDATE_IOMMU_ALL */

/* Device table entries: 256 bits. */
#define DTE_V           (1ull << 0)     /* valid (else: DMA untranslated) */
#define DTE_TV          (1ull << 1)     /* translation information valid */
#define DTE_MODE(n)     ((uint64_t)(n) << 9)    /* page table levels; 0: none */
#define DTE_IR          (1ull << 61)
#define DTE_IW          (1ull << 62)
#define DEV_TAB_ORDER   9               /* 65536 entries of 32 bytes: 2 MiB */

/* Page table entries. */
#define PTE_PR          (1ull << 0)
#define PTE_NEXT(n)     ((uint64_t)(n) << 9)    /* level of the table below; 0: a page */
#define PTE_FC          (1ull << 60)    /* force coherent */
#define PTE_IR          (1ull << 61)
#define PTE_IW          (1ull << 62)

/* Commands: four words, the opcode in the top of the second. */
#define CMD_COMPLETION_WAIT  1
#define CMD_INV_DEVTAB_ENTRY 2
#define CMD_INV_IOMMU_PAGES  3
#define CMD_INV_IOMMU_ALL    8
#define RING_SIZE       PAGE_SIZE       /* 256 entries of 16 bytes */
#define RING_LEN_LOG2   8

/* Events. */
#define EVT_IO_PAGE_FAULT 2
#define EVT_FLAG_RW     0x020           /* a write */

#define MAX_RANGES      64
#define NO_ALIAS        0xffffffffu

struct amdvi {
	struct iommu_unit u;            /* must be first */
	volatile uint8_t *regs;
	uint64_t efr;
	bool all;                       /* translates for every device id */
	int nranges;
	struct {
		uint16_t first, last;
		uint32_t alias;         /* the id their DMA arrives with, or NO_ALIAS */
	} ranges[MAX_RANGES];
	uint8_t *cmds;
	uint32_t cmd_tail;
	uint8_t *events;
	volatile uint64_t *done;        /* written by completion waits */
	uint64_t seq;
	bool firmware_on;               /* found turned on: caches may hold anything */
	bool broken;                    /* stopped answering: don't wait on it again */
};

static uint64_t *devtab;                /* (one for every IOMMU) */
static paddr_t devtab_pa;

static uint64_t rd(const struct amdvi *a, unsigned reg)
{
	return *(volatile uint64_t *)(a->regs + reg);
}

static void wr(struct amdvi *a, unsigned reg, uint64_t v)
{
	*(volatile uint64_t *)(a->regs + reg) = v;
}

/* --------------------------------------------------------------- commands */

static void command(struct amdvi *a, uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3)
{
	uint32_t next = (a->cmd_tail + 16) % RING_SIZE;
	if (a->broken)
		return;
	if (!IOMMU_WAIT((rd(a, CMD_HEAD) & (RING_SIZE - 1)) != next)) {
		printf("iommu: %s: commands are not being taken\n", a->u.name);
		a->broken = true;
		return;
	}
	uint32_t *c = (uint32_t *)(a->cmds + a->cmd_tail);
	c[0] = w0, c[1] = w1, c[2] = w2, c[3] = w3;
	a->cmd_tail = next;
	__asm__ volatile("sfence" ::: "memory");
	wr(a, CMD_TAIL, next);
}

/* Wait until the IOMMU has done every command before this one. */
static void wait_done(struct amdvi *a)
{
	paddr_t pa = virt_to_phys((void *)a->done);
	uint64_t seq = ++a->seq;
	command(a, (uint32_t)pa | 1, (pa >> 32 & 0xfffff) | CMD_COMPLETION_WAIT << 28,
		(uint32_t)seq, seq >> 32);
	if (!a->broken && !IOMMU_WAIT(*a->done == seq)) {
		printf("iommu: %s: commands are not being done\n", a->u.name);
		a->broken = true;
	}
}

static void inv_devtab_entry(struct amdvi *a, uint16_t dev)
{
	command(a, dev, CMD_INV_DEVTAB_ENTRY << 28, 0, 0);
}

/* All of a domain's translations (S=1, PDE=1, every address). */
static void inv_domain(struct amdvi *a, uint16_t id)
{
	command(a, 0, id | CMD_INV_IOMMU_PAGES << 28, 0xfffff000 | 3, 0x7fffffff);
}

/* What firmware may have left in the caches, when it had the IOMMU on. */
static void inv_everything(struct amdvi *a)
{
	if (a->efr & EFR_IA) {
		command(a, 0, CMD_INV_IOMMU_ALL << 28, 0, 0);
		wait_done(a);
		return;
	}
	for (uint32_t i = 0; i < 65536; i++) {
		inv_devtab_entry(a, i);
		inv_domain(a, i);
		if (i % 64 == 63)
			wait_done(a);   /* (keep the ring from filling) */
	}
	wait_done(a);
}

/* ------------------------------------------------------------------ ops */

static struct amdvi *amdvi(struct iommu_unit *u)
{
	return (struct amdvi *)u;
}

static bool amdvi_covers(struct iommu_unit *u, uint32_t dev)
{
	struct amdvi *a = amdvi(u);
	uint16_t id = dev;
	if (a->all)
		return true;
	for (int i = 0; i < a->nranges; i++)
		if (id >= a->ranges[i].first && id <= a->ranges[i].last)
			return true;
	return false;
}

static int amdvi_aliases(struct iommu_unit *u, uint32_t dev, uint32_t *ids, int max)
{
	struct amdvi *a = amdvi(u);
	uint16_t id = dev;
	int n = 0;
	ids[n++] = dev;
	for (int i = 0; i < a->nranges && n < max; i++)
		if (id >= a->ranges[i].first && id <= a->ranges[i].last &&
		    a->ranges[i].alias != NO_ALIAS && a->ranges[i].alias != id)
			ids[n++] = (dev & 0xffff0000) | a->ranges[i].alias;
	return n;
}

static int amdvi_attach(struct iommu_unit *u, uint32_t dev, struct iommu_domain *d)
{
	struct amdvi *a = amdvi(u);
	uint64_t *dte = &devtab[(dev & 0xffff) * 4];

	/* The domain first, while the entry still blocks everything. */
	dte[1] = d->id;
	__asm__ volatile("" ::: "memory");
	dte[0] = DTE_V | DTE_TV | DTE_MODE(u->levels) | d->root | DTE_IR | DTE_IW;
	inv_devtab_entry(a, dev);
	inv_domain(a, d->id);
	wait_done(a);
	return a->broken ? -EIO : 0;
}

static void amdvi_flush(struct iommu_unit *u, struct iommu_domain *d)
{
	struct amdvi *a = amdvi(u);
	inv_domain(a, d->id);
	wait_done(a);
}

static uint64_t amdvi_pte(paddr_t pa, unsigned level, bool leaf, int prot)
{
	if (!leaf)
		return pa | PTE_PR | PTE_NEXT(level - 1) | PTE_IR | PTE_IW;
	return pa | PTE_PR | PTE_FC | (prot & IOMMU_READ ? PTE_IR : 0) |
	       (prot & IOMMU_WRITE ? PTE_IW : 0);
}

static const char *const event_names[] = {
	[1] = "bad device table entry", [2] = "page fault",
	[3] = "device table hardware error", [4] = "page table hardware error",
	[5] = "bad command", [6] = "command hardware error",
	[7] = "IOTLB invalidation timed out", [8] = "bad device request",
};

static void amdvi_poll(struct iommu_unit *u)
{
	struct amdvi *a = amdvi(u);
	uint32_t head = rd(a, EVT_HEAD) & (RING_SIZE - 1), tail = rd(a, EVT_TAIL) & (RING_SIZE - 1);
	int shown = 0, more = 0;

	for (; head != tail; head = (head + 16) % RING_SIZE) {
		const volatile uint32_t *e = (const volatile uint32_t *)(a->events + head);
		unsigned code = e[1] >> 28, flags = (e[1] >> 16) & 0xfff;
		uint64_t addr = e[2] | (uint64_t)e[3] << 32;
		char name[16];
		if (shown++ >= 8) {
			more++;
			continue;
		}
		iommu_dev_name(e[0] & 0xffff, name);
		if (code == EVT_IO_PAGE_FAULT)
			log(LOG_WARNING, "iommu: %s: device %s: blocked DMA %s at %#lx\n",
			    u->name, name, flags & EVT_FLAG_RW ? "write" : "read", addr);
		else
			log(LOG_WARNING, "iommu: %s: %s (device %s, address %#lx)\n", u->name,
			    code < ARRAY_SIZE(event_names) && event_names[code] ?
			    event_names[code] : "event", name, addr);
	}
	wr(a, EVT_HEAD, head);
	if (more)
		printf("iommu: %s: and %d more\n", u->name, more);
	if (rd(a, STATUS) & STS_EVT_OVERFLOW) {
		printf("iommu: %s: event log overflowed\n", u->name);
		wr(a, STATUS, STS_EVT_OVERFLOW);        /* (write 1 to clear) */
		uint64_t ctl = rd(a, CONTROL);
		wr(a, CONTROL, ctl & ~CTL_EVTLOG_EN);
		wr(a, EVT_HEAD, 0);
		wr(a, EVT_TAIL, 0);
		wr(a, CONTROL, ctl);
	}
}

static const struct iommu_ops amdvi_ops = {
	.covers = amdvi_covers,
	.aliases = amdvi_aliases,
	.attach = amdvi_attach,
	.flush = amdvi_flush,
	.pte = amdvi_pte,
	.poll = amdvi_poll,
};

/* ------------------------------------------------------------- set up */

static void add_range(struct amdvi *a, uint16_t first, uint16_t last, uint32_t alias)
{
	if (a->nranges == MAX_RANGES) {
		printf("iommu: %s: too many device ranges\n", a->u.name);
		return;
	}
	a->ranges[a->nranges++] = (typeof(a->ranges[0])){ first, last, alias };
}

/* The devices an IVHD block says its IOMMU translates for. */
static void parse_devices(struct amdvi *a, const uint8_t *p, const uint8_t *end)
{
	uint16_t start = 0;
	uint32_t alias = NO_ALIAS;
	bool open = false;

	while (p < end) {
		uint8_t type = p[0];
		size_t len = type < 0x40 ? 4 : type < 0x80 ? 8 :
			     type == IVHD_DEV_ACPI && p + 22 <= end ? 22u + p[21] : 0;
		if (!len || p + len > end)
			break;
		uint16_t id = p[1] | p[2] << 8;
		switch (type) {
		case IVHD_DEV_ALL:
			a->all = true;
			break;
		case IVHD_DEV_SELECT:
		case IVHD_DEV_EXT:
		case IVHD_DEV_ACPI:
			add_range(a, id, id, NO_ALIAS);
			break;
		case IVHD_DEV_ALIAS:
			add_range(a, id, id, p[5] | p[6] << 8);
			break;
		case IVHD_DEV_RANGE:
		case IVHD_DEV_EXT_RANGE:
		case IVHD_DEV_ALIAS_RANGE:
			start = id;
			alias = type == IVHD_DEV_ALIAS_RANGE ? (uint32_t)(p[5] | p[6] << 8) : NO_ALIAS;
			open = true;
			break;
		case IVHD_DEV_RANGE_END:
			if (open && id >= start)
				add_range(a, start, id, alias);
			open = false;
			break;
		}
		p += len;
	}
}

static struct amdvi *setup(const struct ivhd *h)
{
	size_t hdr = h->h.type == IVHD_TYPE_10 ? 24 : 40;
	if (h->h.length < hdr)
		return NULL;
	struct amdvi *a = kmem_zalloc(sizeof(*a));
	if (!a)
		return NULL;
	a->u.ops = &amdvi_ops;
	a->u.kind = IOMMU_AMDVI;
	snprintf(a->u.name, sizeof(a->u.name), "AMD-Vi at %#lx", h->base);
	a->u.segment = h->segment;
	a->u.levels = 4;                /* (every AMD-Vi walks 4 levels: HATS) */
	a->u.coherent = true;           /* (it snoops; and PTE_FC) */
	a->u.ndomains = 65536;
	a->efr = h->h.type == IVHD_TYPE_10 ? 0 : h->efr;
	parse_devices(a, (const uint8_t *)h + hdr, (const uint8_t *)h + h->h.length);

	a->regs = vm_map_device(h->base, REGS_SIZE, PMAP_NOCACHE);
	paddr_t cmds = vm_phys_alloc_zeroed(0), events = vm_phys_alloc_zeroed(0);
	paddr_t done = vm_phys_alloc_zeroed(0);
	if (!cmds || !events || !done) {
		printf("iommu: %s: out of memory\n", a->u.name);
		return NULL;
	}
	a->cmds = phys_to_virt(cmds);
	a->events = phys_to_virt(events);
	a->done = phys_to_virt(done);

	/* Off while we set it up; firmware may have turned it on. */
	uint64_t ctl = rd(a, CONTROL);
	a->firmware_on = ctl & CTL_IOMMU_EN;
	wr(a, CONTROL, ctl & ~(CTL_IOMMU_EN | CTL_CMDBUF_EN | CTL_EVTLOG_EN | CTL_EVTINT_EN |
			      CTL_COMWAIT_INT));
	wr(a, DEV_TAB_BASE, devtab_pa | ((1u << DEV_TAB_ORDER) - 1));
	wr(a, CMD_BUF_BASE, cmds | (uint64_t)RING_LEN_LOG2 << 56);
	wr(a, CMD_HEAD, 0);
	wr(a, CMD_TAIL, 0);
	wr(a, EVT_LOG_BASE, events | (uint64_t)RING_LEN_LOG2 << 56);
	wr(a, EVT_HEAD, 0);
	wr(a, EVT_TAIL, 0);
	wr(a, STATUS, rd(a, STATUS));   /* (clear what is pending) */
	ctl = CTL_COHERENT | CTL_INV_TIMEOUT(4) | CTL_CMDBUF_EN | CTL_EVTLOG_EN |
	      (h->h.flags & IVHD_FLAG_HT_TUN ? CTL_HT_TUN_EN : 0) |
	      (h->h.flags & IVHD_FLAG_PASS_PW ? CTL_PASS_PW : 0) |
	      (h->h.flags & IVHD_FLAG_RES_PASS_PW ? CTL_RES_PASS_PW : 0) |
	      (h->h.flags & IVHD_FLAG_ISOC ? CTL_ISOC : 0);
	wr(a, CONTROL, ctl);
	if (a->firmware_on)
		inv_everything(a);
	return a->broken ? NULL : a;
}

static void reserve(const struct ivmd *m, uint16_t segment)
{
	if (!(m->h.flags & (IVMD_FLAG_UNITY | IVMD_FLAG_EXCL)))
		return;
	int prot = (m->h.flags & IVMD_FLAG_IR ? IOMMU_READ : 0) |
		   (m->h.flags & IVMD_FLAG_IW ? IOMMU_WRITE : 0);
	if (m->h.flags & IVMD_FLAG_EXCL)
		prot = IOMMU_READ | IOMMU_WRITE;        /* (exclusion: not translated at all) */
	uint32_t first = IOMMU_DEV(segment, 0, 0, 0), last = IOMMU_DEV(segment, 255, 31, 7);
	if (m->h.type != IVMD_TYPE_ALL) {
		first = (uint32_t)segment << 16 | m->h.devid;
		last = m->h.type == IVMD_TYPE_RANGE ? (uint32_t)segment << 16 | m->aux : first;
	}
	iommu_reserve(first, last, m->start, m->length, prot);
}

void amdvi_init(void)
{
	const struct acpi_ivrs *ivrs = (const void *)acpi_find_table("IVRS", 0);
	if (!ivrs || ivrs->hdr.length < sizeof(*ivrs))
		return;
	const uint8_t *start = (const uint8_t *)(ivrs + 1), *end = (const uint8_t *)ivrs +
								ivrs->hdr.length, *p;

	/* The most detailed kind of IVHD the firmware gives. */
	uint8_t best = 0;
	for (p = start; p + sizeof(struct ivrs_block) <= end; p += ((const struct ivrs_block *)p)->length) {
		const struct ivrs_block *b = (const void *)p;
		if (b->length < sizeof(*b))
			break;
		if ((b->type == IVHD_TYPE_10 || b->type == IVHD_TYPE_11 || b->type == IVHD_TYPE_40) &&
		    b->type > best)
			best = b->type;
	}
	if (!best)
		return;
	devtab_pa = vm_phys_alloc_zeroed(DEV_TAB_ORDER);
	if (!devtab_pa) {
		log(LOG_ERR, "iommu: AMD-Vi: no memory for the device table\n");
		return;
	}
	devtab = phys_to_virt(devtab_pa);
	for (uint32_t i = 0; i < 65536; i++)
		devtab[i * 4] = DTE_V | DTE_TV;         /* blocked */

	struct amdvi *found[16];
	int n = 0;
	for (p = start; p + sizeof(struct ivrs_block) <= end; p += ((const struct ivrs_block *)p)->length) {
		const struct ivrs_block *b = (const void *)p;
		if (b->length < sizeof(*b))
			break;
		if (b->type != best || n == (int)ARRAY_SIZE(found))
			continue;
		const struct ivhd *h = (const void *)b;
		if (h->segment != 0) {
			printf("iommu: AMD-Vi at %#lx: PCI segment %u is not supported\n",
			       h->base, h->segment);
			continue;
		}
		struct amdvi *a = setup(h);
		if (!a)
			continue;
		iommu_register(&a->u);
		found[n++] = a;
	}
	if (!n)
		return;

	/* Memory devices go on using, then translation on. */
	for (p = start; p + sizeof(struct ivrs_block) <= end; p += ((const struct ivrs_block *)p)->length) {
		const struct ivrs_block *b = (const void *)p;
		if (b->length < sizeof(*b))
			break;
		if ((b->type == IVMD_TYPE_ALL || b->type == IVMD_TYPE_SELECT ||
		     b->type == IVMD_TYPE_RANGE) && b->length >= sizeof(struct ivmd))
			reserve((const struct ivmd *)b, 0);
	}
	for (int i = 0; i < n; i++)
		wr(found[i], CONTROL, rd(found[i], CONTROL) | CTL_IOMMU_EN);
}
