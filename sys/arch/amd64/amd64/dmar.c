/*
 * VT-d: Intel's DMA remapping (Intel Virtualization Technology for
 * Directed I/O, Architecture Specification).  See sys/dev/iommu/iommu.c
 * for what is done with it.
 *
 * The DMAR table lists the remapping units (DRHD), each with the
 * devices it translates for (its scope), or every device that is in no
 * other's (INCLUDE_PCI_ALL), and memory that devices go on using
 * (RMRR), which is mapped for them before translation is turned on.
 * Scopes name devices by a path of (device, function) from a bus, so
 * they are followed through the bridges at boot, as are the bridges a
 * device's DMA may arrive through under another requester id (an
 * alias): a PCIe-to-PCI bridge's, or a conventional bridge's own.
 *
 * Each unit looks a requester id up in a root table (by bus), then a
 * context table (by device and function) whose entry gives the domain
 * and its page tables.  An entry not present blocks the device's DMA,
 * so every device is blocked until it is given a domain.  Interrupts
 * pass, untranslated: there is no interrupt remapping here.
 *
 * Invalidations (of context entries, and of a domain's translations)
 * go through the invalidation queue, where a unit has one, a wait
 * descriptor having it write a word of ours when all before it are
 * done; else through registers.  Faults are kept in fault recording
 * registers, which iommu_poll reads.
 *
 * Whatever the firmware left on (translation, the queue, interrupt
 * remapping, protected memory ranges) is turned off first, and only
 * protected memory stays off: the unit's own tables replace it.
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
#define CAP             0x08
#define  CAP_ND(c)       ((c) & 7)                      /* 2^(4 + 2 ND) domain ids */
#define  CAP_RWBF        (1ull << 4)                    /* flush the write buffer */
#define  CAP_CM          (1ull << 7)                    /* caching mode: caches "not present" */
#define  CAP_SAGAW(c)    (((c) >> 8) & 0x1f)            /* bit 1: 3 levels, bit 2: 4 */
#define  CAP_FRO(c)      ((((c) >> 24) & 0x3ff) * 16)   /* fault recording registers */
#define  CAP_NFR(c)      ((((c) >> 40) & 0xff) + 1)     /* ... how many */
#define  CAP_DWD         (1ull << 54)                   /* write draining */
#define  CAP_DRD         (1ull << 55)                   /* read draining */
#define ECAP            0x10
#define  ECAP_C          (1ull << 0)                    /* table walks snoop */
#define  ECAP_QI         (1ull << 1)                    /* invalidation queue */
#define  ECAP_IRO(e)     ((((e) >> 8) & 0x3ff) * 16)    /* IOTLB registers */
#define GCMD            0x18                            /* (32 bits) */
#define GSTS            0x1c                            /* (32 bits): the same bits */
#define  GCMD_TE         (1u << 31)                     /* translation */
#define  GCMD_SRTP       (1u << 30)                     /* set the root table (once) */
#define  GCMD_WBF        (1u << 27)                     /* flush the write buffer (once) */
#define  GCMD_QIE        (1u << 26)                     /* the invalidation queue */
#define  GCMD_IRE        (1u << 25)                     /* interrupt remapping */
#define  GCMD_KEEP       0x96ffffffu                    /* GSTS bits that mean the same in GCMD */
#define RTADDR          0x20
#define CCMD            0x28                            /* context invalidation */
#define  CCMD_ICC        (1ull << 63)
#define  CCMD_GLOBAL     (1ull << 61)
#define FSTS            0x34                            /* (32 bits) */
#define  FSTS_PFO        (1u << 0)                      /* fault records overflowed */
#define  FSTS_PPF        (1u << 1)                      /* faults recorded */
#define  FSTS_IQE        (1u << 4)                      /* bad invalidation descriptor */
#define  FSTS_ERRORS     0x7du                          /* (write 1 to clear) */
#define  FSTS_FRI(s)     (((s) >> 8) & 0xff)            /* the first record */
#define FECTL           0x38                            /* (32 bits) */
#define  FECTL_IM        (1u << 31)                     /* no fault interrupts: we poll */
#define PMEN            0x64                            /* (32 bits) */
#define  PMEN_EPM        (1u << 31)
#define  PMEN_PRS        (1u << 0)
#define IQH             0x80
#define IQT             0x88
#define IQA             0x90                            /* the queue; 0: 256 descriptors */
/* IOTLB invalidation, at ECAP_IRO + 8. */
#define  IOTLB_IVT       (1ull << 63)
#define  IOTLB_GLOBAL    (1ull << 60)
#define  IOTLB_DOMAIN    (2ull << 60)
#define  IOTLB_DR        (1ull << 49)
#define  IOTLB_DW        (1ull << 48)
#define  IOTLB_DID(d)    ((uint64_t)(d) << 32)

/* Invalidation descriptors: 128 bits. */
#define INV_CONTEXT      0x1
#define INV_IOTLB        0x2
#define INV_WAIT         0x5
#define  INV_GLOBAL      (1ull << 4)
#define  INV_DOMAIN      (2ull << 4)
#define  INV_DW          (1ull << 6)
#define  INV_DR          (1ull << 7)
#define  INV_DID(d)      ((uint64_t)(d) << 16)
#define  INV_WAIT_SW     (1ull << 5)                    /* write the status word */
#define QUEUE_SIZE      PAGE_SIZE                       /* 256 descriptors */

/* Root and context entries: 128 bits; page table entries. */
#define ENTRY_P         (1ull << 0)
#define CTX_AW(n)       ((uint64_t)(n) << 0)            /* 1: 3 levels, 2: 4 */
#define CTX_DID(d)      ((uint64_t)(d) << 8)
#define PTE_R           (1ull << 0)
#define PTE_W           (1ull << 1)

#define MAX_SCOPES      32
#define MAX_BRIDGES     64
#define NO_ALIAS        0xffffffffu

struct dmar {
	struct iommu_unit u;            /* must be first */
	volatile uint8_t *regs;
	uint64_t cap, ecap;
	bool all;                       /* INCLUDE_PCI_ALL: what no other unit takes */
	int nscopes;
	struct {
		uint32_t dev;           /* a device, or a bridge and ... */
		int first_bus, last_bus;        /* ... the buses below it (else -1) */
	} scopes[MAX_SCOPES];
	uint64_t *root;                 /* 256 entries, of each bus's context table */
	uint64_t *context[256];
	uint64_t *queue;                /* the invalidation queue, if any */
	uint32_t queue_tail;
	volatile uint32_t *done;        /* written by wait descriptors */
	uint32_t seq;
	bool broken;                    /* stopped answering: don't wait on it again */
};

/* The bridges found at boot: a requester id's path to the root complex. */
static struct bridge {
	uint32_t dev;
	uint8_t secondary, subordinate;
	int pcie_type;                  /* its PCIe port type, or -1: conventional PCI */
} bridges[MAX_BRIDGES];
static int nbridges;

#define PCIE_PCI_BRIDGE 7               /* PCIe to PCI(-X) bridge */

static uint32_t rd32(const struct dmar *m, unsigned reg)
{
	return *(volatile uint32_t *)(m->regs + reg);
}

static void wr32(struct dmar *m, unsigned reg, uint32_t v)
{
	*(volatile uint32_t *)(m->regs + reg) = v;
}

static uint64_t rd64(const struct dmar *m, unsigned reg)
{
	return *(volatile uint64_t *)(m->regs + reg);
}

static void wr64(struct dmar *m, unsigned reg, uint64_t v)
{
	*(volatile uint64_t *)(m->regs + reg) = v;
}

/* Turn a persistent GCMD bit on or off, and wait until it has taken. */
static bool gcmd(struct dmar *m, uint32_t bit, bool on)
{
	uint32_t v = rd32(m, GSTS) & GCMD_KEEP;
	wr32(m, GCMD, on ? v | bit : v & ~bit);
	return IOMMU_WAIT(!!(rd32(m, GSTS) & bit) == on);
}

static void stopped(struct dmar *m, const char *what)
{
	printf("iommu: %s: %s\n", m->u.name, what);
	m->broken = true;
}

/* ---------------------------------------------------------- invalidation */

static void submit(struct dmar *m, uint64_t lo, uint64_t hi)
{
	uint32_t next = (m->queue_tail + 16) % QUEUE_SIZE;
	if (m->broken)
		return;
	if (!IOMMU_WAIT((rd64(m, IQH) & (QUEUE_SIZE - 1)) != next)) {
		stopped(m, "invalidations are not being taken");
		return;
	}
	m->queue[m->queue_tail / 8] = lo;
	m->queue[m->queue_tail / 8 + 1] = hi;
	iommu_sync(&m->u, &m->queue[m->queue_tail / 8], 16);
	m->queue_tail = next;
	__asm__ volatile("sfence" ::: "memory");
	wr64(m, IQT, next);
}

/* Wait until the unit has done every invalidation before this one. */
static void wait_done(struct dmar *m)
{
	if (!m->queue || m->broken)
		return;                 /* (registers: each is done before the next) */
	uint32_t seq = ++m->seq;
	submit(m, INV_WAIT | INV_WAIT_SW | (uint64_t)seq << 32, virt_to_phys((void *)m->done));
	if (!m->broken && !IOMMU_WAIT(*m->done == seq))
		stopped(m, rd32(m, FSTS) & FSTS_IQE ? "bad invalidation" :
			   "invalidations are not being done");
}

/* Writes to tables reach the unit, where it has a write buffer to flush. */
static void flush_write_buffer(struct dmar *m)
{
	if (!(m->cap & CAP_RWBF) || m->broken)
		return;
	wr32(m, GCMD, (rd32(m, GSTS) & GCMD_KEEP) | GCMD_WBF);
	if (!IOMMU_WAIT(!(rd32(m, GSTS) & GCMD_WBF)))
		stopped(m, "the write buffer is not being flushed");
}

/* Every context entry cached. */
static void inv_contexts(struct dmar *m)
{
	if (m->queue) {
		submit(m, INV_CONTEXT | INV_GLOBAL, 0);
		return;
	}
	if (m->broken)
		return;
	wr64(m, CCMD, CCMD_ICC | CCMD_GLOBAL);
	if (!IOMMU_WAIT(!(rd64(m, CCMD) & CCMD_ICC)))
		stopped(m, "context entries are not being invalidated");
}

/* A domain's translations (id 0: every domain's). */
static void inv_iotlb(struct dmar *m, uint16_t id)
{
	bool dw = m->cap & CAP_DWD, dr = m->cap & CAP_DRD;
	if (m->queue) {
		submit(m, INV_IOTLB | (id ? INV_DOMAIN | INV_DID(id) : INV_GLOBAL) |
			  (dw ? INV_DW : 0) | (dr ? INV_DR : 0), 0);
		return;
	}
	if (m->broken)
		return;
	unsigned reg = ECAP_IRO(m->ecap) + 8;
	wr64(m, reg, IOTLB_IVT | (id ? IOTLB_DOMAIN | IOTLB_DID(id) : IOTLB_GLOBAL) |
		     (dw ? IOTLB_DW : 0) | (dr ? IOTLB_DR : 0));
	if (!IOMMU_WAIT(!(rd64(m, reg) & IOTLB_IVT)))
		stopped(m, "translations are not being invalidated");
}

/* ------------------------------------------------------------------ ops */

static struct dmar *dmar(struct iommu_unit *u)
{
	return (struct dmar *)u;
}

static bool dmar_covers(struct iommu_unit *u, uint32_t dev)
{
	struct dmar *m = dmar(u);
	int bus = (dev >> 8) & 0xff;
	if (m->all)
		return true;            /* (asked last: no other unit took it) */
	for (int i = 0; i < m->nscopes; i++)
		if (m->scopes[i].dev == dev ||
		    (bus >= m->scopes[i].first_bus && bus <= m->scopes[i].last_bus))
			return true;
	return false;
}

/* The bridge whose secondary bus 'bus' is, or NULL (the root bus). */
static const struct bridge *bridge_to(unsigned bus)
{
	for (int i = 0; i < nbridges; i++)
		if (bridges[i].secondary == bus && bus != 0)
			return &bridges[i];
	return NULL;
}

/*
 * A conventional PCI bus has no requester ids: a bridge from PCIe puts
 * (its secondary bus, 0, 0) on what it forwards, a conventional bridge
 * its own.  So go up from dev, noting each.
 */
static int dmar_aliases(struct iommu_unit *u, uint32_t dev, uint32_t *ids, int max)
{
	int n = 0;
	uint32_t seg = dev & 0xffff0000;
	ids[n++] = dev;
	const struct bridge *b = bridge_to((dev >> 8) & 0xff);
	for (int depth = 0; b && depth < 16; depth++, b = bridge_to((b->dev >> 8) & 0xff)) {
		uint32_t alias = NO_ALIAS;
		if (b->pcie_type == PCIE_PCI_BRIDGE)
			alias = seg | IOMMU_DEV(0, b->secondary, 0, 0);
		else if (b->pcie_type < 0)
			alias = seg | (b->dev & 0xffff);
		bool seen = alias == NO_ALIAS;
		for (int i = 0; i < n && !seen; i++)
			seen = ids[i] == alias;
		if (!seen && n < max && dmar_covers(u, alias))
			ids[n++] = alias;
	}
	return n;
}

static int dmar_attach(struct iommu_unit *u, uint32_t dev, struct iommu_domain *d)
{
	struct dmar *m = dmar(u);
	unsigned bus = (dev >> 8) & 0xff, devfn = dev & 0xff;

	if (!m->context[bus]) {
		paddr_t pa = vm_phys_alloc_zeroed(0);
		if (!pa)
			return -ENOMEM;
		m->context[bus] = phys_to_virt(pa);
		iommu_sync(u, m->context[bus], PAGE_SIZE);
		m->root[bus * 2] = pa | ENTRY_P;
		iommu_sync(u, &m->root[bus * 2], 16);
	}
	/* The domain first, while the entry still blocks everything. */
	uint64_t *ctx = &m->context[bus][devfn * 2];
	ctx[1] = CTX_AW(u->levels - 2) | CTX_DID(d->id);
	iommu_sync(u, &ctx[1], 8);
	__asm__ volatile("" ::: "memory");
	ctx[0] = d->root | ENTRY_P;     /* (translation type 0: untranslated requests only) */
	iommu_sync(u, &ctx[0], 8);

	flush_write_buffer(m);
	inv_contexts(m);
	inv_iotlb(m, d->id);
	wait_done(m);
	return m->broken ? -EIO : 0;
}

static void dmar_flush(struct iommu_unit *u, struct iommu_domain *d)
{
	struct dmar *m = dmar(u);
	flush_write_buffer(m);
	inv_iotlb(m, d->id);
	wait_done(m);
}

static uint64_t dmar_pte(paddr_t pa, unsigned level, bool leaf, int prot)
{
	(void)level;
	if (!leaf)
		return pa | PTE_R | PTE_W;
	return pa | (prot & IOMMU_READ ? PTE_R : 0) | (prot & IOMMU_WRITE ? PTE_W : 0);
}

static const char *const fault_reasons[] = {
	[0x1] = "no root entry", [0x2] = "no context entry", [0x3] = "bad context entry",
	[0x4] = "beyond the address width", [0x5] = "not writable", [0x6] = "not readable",
	[0x7] = "bad page table", [0x8] = "bad root table", [0x9] = "bad context table",
	[0xa] = "reserved bits in a root entry", [0xb] = "reserved bits in a context entry",
	[0xc] = "reserved bits in a page table entry", [0xd] = "translation type blocked",
};

static void dmar_poll(struct iommu_unit *u)
{
	struct dmar *m = dmar(u);
	uint32_t sts = rd32(m, FSTS);
	unsigned nfr = CAP_NFR(m->cap), fro = CAP_FRO(m->cap);
	int shown = 0, more = 0;

	if (!(sts & (FSTS_PPF | FSTS_ERRORS)))
		return;
	for (unsigned i = FSTS_FRI(sts), n = 0; n < nfr && (sts & FSTS_PPF); n++, i = (i + 1) % nfr) {
		unsigned reg = fro + i * 16;
		uint64_t hi = rd64(m, reg + 8);
		if (!(hi & (1ull << 63)))
			break;
		uint64_t addr = rd64(m, reg) & ~0xfffull;
		unsigned reason = (hi >> 32) & 0xff;
		bool read = hi & (1ull << 62);
		wr32(m, reg + 12, 1u << 31);    /* (F: write 1 to clear) */
		if (shown++ >= 8) {
			more++;
			continue;
		}
		char name[16];
		iommu_dev_name(hi & 0xffff, name);
		log(LOG_WARNING, "iommu: %s: device %s: blocked DMA %s at %#lx (%s)\n",
		    u->name, name, read ? "read" : "write", addr,
		    reason < ARRAY_SIZE(fault_reasons) && fault_reasons[reason] ?
		    fault_reasons[reason] : "fault");
	}
	if (more)
		printf("iommu: %s: and %d more\n", u->name, more);
	if (sts & FSTS_PFO)
		printf("iommu: %s: fault records overflowed\n", u->name);
	if (sts & FSTS_IQE)
		log(LOG_ERR, "iommu: %s: bad invalidation\n", u->name);
	wr32(m, FSTS, sts & FSTS_ERRORS);
}

static const struct iommu_ops dmar_ops = {
	.covers = dmar_covers,
	.aliases = dmar_aliases,
	.attach = dmar_attach,
	.flush = dmar_flush,
	.pte = dmar_pte,
	.poll = dmar_poll,
};

/* ------------------------------------------------------- PCI at boot */

/* The function's PCIe port type, or -1 if it has no PCIe capability. */
static int pcie_type(uint32_t dev)
{
	unsigned bus = (dev >> 8) & 0xff, d = (dev >> 3) & 0x1f, fn = dev & 7;
	if (!(pci_cfg_read(bus, d, fn, 0x06, 2) & (1u << 4)))
		return -1;              /* no capabilities */
	unsigned cap = pci_cfg_read(bus, d, fn, 0x34, 1) & 0xfc;
	for (int n = 0; cap && n < 48; n++) {
		if (pci_cfg_read(bus, d, fn, cap, 1) == 0x10)
			return (pci_cfg_read(bus, d, fn, cap + 2, 2) >> 4) & 0xf;
		cap = pci_cfg_read(bus, d, fn, cap + 1, 1) & 0xfc;
	}
	return -1;
}

static void find_bridges(void)
{
	for (int i = 0; i < iommu_npci && nbridges < MAX_BRIDGES; i++) {
		if (iommu_pci[i].header != 1)
			continue;
		uint32_t dev = iommu_pci[i].dev;
		unsigned bus = (dev >> 8) & 0xff, d = (dev >> 3) & 0x1f, fn = dev & 7;
		bridges[nbridges++] = (struct bridge){
			.dev = dev,
			.secondary = pci_cfg_read(bus, d, fn, 0x19, 1),
			.subordinate = pci_cfg_read(bus, d, fn, 0x1a, 1),
			.pcie_type = pcie_type(dev),
		};
	}
}

/*
 * The device a scope names, following its path through bridges, and
 * if it is a bridge, the buses below it (else -1, -1).  False if the
 * scope is not of a PCI device, or leads nowhere.
 */
static bool resolve(const struct dmar_scope *s, uint32_t *dev, int *first_bus, int *last_bus)
{
	if ((s->type != DMAR_SCOPE_ENDPOINT && s->type != DMAR_SCOPE_BRIDGE) ||
	    s->length < sizeof(*s) + 2)
		return false;
	const uint8_t *path = (const uint8_t *)(s + 1);
	int n = (s->length - sizeof(*s)) / 2;
	unsigned bus = s->start_bus;
	for (int i = 0; i < n - 1; i++) {
		bus = pci_cfg_read(bus, path[i * 2], path[i * 2 + 1], 0x19, 1);
		if (bus == 0 || bus == 0xff)
			return false;
	}
	unsigned d = path[(n - 1) * 2], fn = path[(n - 1) * 2 + 1];
	*dev = IOMMU_DEV(0, bus, d, fn);
	*first_bus = *last_bus = -1;
	if (s->type == DMAR_SCOPE_BRIDGE) {
		unsigned sec = pci_cfg_read(bus, d, fn, 0x19, 1);
		unsigned sub = pci_cfg_read(bus, d, fn, 0x1a, 1);
		if (sec && sec != 0xff && sub >= sec)
			*first_bus = sec, *last_bus = sub;
	}
	return true;
}

/* ------------------------------------------------------------- set up */

static struct dmar *setup(const struct dmar_drhd *h)
{
	struct dmar *m = kmem_zalloc(sizeof(*m));
	if (!m)
		return NULL;
	m->u.ops = &dmar_ops;
	m->u.kind = IOMMU_VTD;
	snprintf(m->u.name, sizeof(m->u.name), "VT-d at %#lx", h->base);
	m->u.segment = h->segment;
	m->all = h->flags & DRHD_INCLUDE_PCI_ALL;

	size_t size = PAGE_SIZE << MIN(h->size, 4);
	m->regs = vm_map_device(h->base, size, PMAP_NOCACHE);
	m->cap = rd64(m, CAP);
	m->ecap = rd64(m, ECAP);
	size_t need = MAX(ECAP_IRO(m->ecap) + 16, CAP_FRO(m->cap) + CAP_NFR(m->cap) * 16);
	if (need > size)
		m->regs = vm_map_device(h->base, ALIGN_UP(need, PAGE_SIZE), PMAP_NOCACHE);

	unsigned sagaw = CAP_SAGAW(m->cap);
	if (!(sagaw & 6)) {
		log(LOG_ERR, "iommu: %s: no 3- or 4-level page tables (SAGAW %#x)\n", m->u.name, sagaw);
		return NULL;
	}
	m->u.levels = sagaw & 4 ? 4 : 3;
	m->u.coherent = m->ecap & ECAP_C;
	m->u.ndomains = MIN(1u << (4 + 2 * CAP_ND(m->cap)), 65536u);

	/* The devices it covers. */
	const uint8_t *p = (const uint8_t *)(h + 1), *end = (const uint8_t *)h + h->h.length;
	for (; p + sizeof(struct dmar_scope) <= end; p += ((const struct dmar_scope *)p)->length) {
		const struct dmar_scope *s = (const void *)p;
		if (s->length < sizeof(*s) || p + s->length > end)
			break;
		if (m->nscopes == MAX_SCOPES) {
			printf("iommu: %s: too many device scopes\n", m->u.name);
			break;
		}
		typeof(m->scopes[0]) *sc = &m->scopes[m->nscopes];
		if (resolve(s, &sc->dev, &sc->first_bus, &sc->last_bus))
			m->nscopes++;
	}

	paddr_t root = vm_phys_alloc_zeroed(0), done = vm_phys_alloc_zeroed(0);
	paddr_t queue = m->ecap & ECAP_QI ? vm_phys_alloc_zeroed(0) : 0;
	if (!root || !done || (m->ecap & ECAP_QI && !queue)) {
		printf("iommu: %s: out of memory\n", m->u.name);
		return NULL;
	}
	m->root = phys_to_virt(root);
	m->done = phys_to_virt(done);
	iommu_sync(&m->u, m->root, PAGE_SIZE);

	/* Off, whatever the firmware left on, while we set it up. */
	uint32_t sts = rd32(m, GSTS);
	if (sts & GCMD_TE && !gcmd(m, GCMD_TE, false))
		stopped(m, "translation cannot be turned off");
	if (sts & GCMD_IRE)
		gcmd(m, GCMD_IRE, false);
	if (sts & GCMD_QIE) {
		IOMMU_WAIT(rd64(m, IQH) == rd64(m, IQT));
		gcmd(m, GCMD_QIE, false);
	}
	wr32(m, FECTL, FECTL_IM);
	wr32(m, FSTS, FSTS_ERRORS);
	for (unsigned i = 0; i < CAP_NFR(m->cap); i++)
		wr32(m, CAP_FRO(m->cap) + i * 16 + 12, 1u << 31);

	if (queue) {
		m->queue = phys_to_virt(queue);
		wr64(m, IQT, 0);
		wr64(m, IQA, queue);    /* (256 descriptors of 128 bits) */
		if (!gcmd(m, GCMD_QIE, true))
			stopped(m, "the invalidation queue cannot be turned on");
	}
	wr64(m, RTADDR, root);
	wr32(m, GCMD, (rd32(m, GSTS) & GCMD_KEEP) | GCMD_SRTP);
	if (!IOMMU_WAIT(rd32(m, GSTS) & GCMD_SRTP))
		stopped(m, "the root table is not being taken");
	flush_write_buffer(m);
	inv_contexts(m);
	inv_iotlb(m, 0);
	wait_done(m);
	return m->broken ? NULL : m;
}

/* Turn translation on, then the protected memory ranges off (the tables guard instead). */
static void enable(struct dmar *m)
{
	if (!gcmd(m, GCMD_TE, true)) {
		stopped(m, "translation cannot be turned on");
		return;
	}
	if (rd32(m, PMEN) & (PMEN_EPM | PMEN_PRS)) {
		wr32(m, PMEN, 0);
		IOMMU_WAIT(!(rd32(m, PMEN) & PMEN_PRS));
	}
}

static void reserve(const struct dmar_rmrr *r)
{
	if (r->segment != 0 || r->limit < r->base) {
		printf("iommu: VT-d: reserved memory %#lx-%#lx: ignored\n", r->base, r->limit);
		return;
	}
	const uint8_t *p = (const uint8_t *)(r + 1), *end = (const uint8_t *)r + r->h.length;
	for (; p + sizeof(struct dmar_scope) <= end; p += ((const struct dmar_scope *)p)->length) {
		const struct dmar_scope *s = (const void *)p;
		uint32_t dev;
		int first, last;
		if (s->length < sizeof(*s) || p + s->length > end)
			break;
		char name[16];
		if (!resolve(s, &dev, &first, &last)) {
			log(LOG_WARNING, "iommu: VT-d: reserved memory %#lx-%#lx: no device "
			    "for its scope\n", r->base, r->limit);
			continue;
		}
		iommu_dev_name(dev, name);
		printf("iommu: VT-d: reserved memory %#lx-%#lx for %s%s\n", r->base, r->limit,
		       name, first >= 0 ? " and the buses behind it" : "");
		size_t size = r->limit - r->base + 1;
		int prot = IOMMU_READ | IOMMU_WRITE;
		iommu_reserve(dev, dev, r->base, size, prot);
		if (first >= 0)
			iommu_reserve(IOMMU_DEV(0, first, 0, 0), IOMMU_DEV(0, last, 31, 7), r->base,
				      size, prot);
	}
}

/* The DMAR's entries, of one type. */
#define FOREACH_ENTRY(dmar, e, t)                                                       \
	for (const struct dmar_entry *e = (const void *)((dmar) + 1);                   \
	     (const uint8_t *)e + sizeof(*e) <= (const uint8_t *)(dmar) + (dmar)->hdr.length && \
	     e->length >= sizeof(*e);                                                   \
	     e = (const void *)((const uint8_t *)e + e->length))                        \
		if (e->type == (t))

void dmar_init(void)
{
	const struct acpi_dmar *t = (const void *)acpi_find_table("DMAR", 0);
	if (!t || t->hdr.length < sizeof(*t))
		return;
	find_bridges();

	/* Units with scopes first: a device in none of them is the catch-all's. */
	struct dmar *found[16];
	int n = 0;
	for (int pass = 0; pass < 2; pass++) {
		FOREACH_ENTRY(t, e, DMAR_DRHD) {
			const struct dmar_drhd *h = (const void *)e;
			if (e->length < sizeof(*h) || n == (int)ARRAY_SIZE(found))
				continue;
			if (!!(h->flags & DRHD_INCLUDE_PCI_ALL) != pass)
				continue;
			if (h->segment != 0) {
				printf("iommu: VT-d at %#lx: PCI segment %u is not supported\n",
				       h->base, h->segment);
				continue;
			}
			struct dmar *m = setup(h);
			if (!m)
				continue;
			iommu_register(&m->u);
			found[n++] = m;
		}
	}
	if (!n)
		return;

	/* Memory devices go on using, then translation on. */
	FOREACH_ENTRY(t, e, DMAR_RMRR) {
		if (e->length >= sizeof(struct dmar_rmrr))
			reserve((const struct dmar_rmrr *)e);
	}
	for (int i = 0; i < n; i++)
		enable(found[i]);
}
