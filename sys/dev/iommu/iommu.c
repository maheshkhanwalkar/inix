/*
 * DMA remapping, the machine independent part (see <sys/iommu.h>).
 *
 * An IOMMU sits between devices and memory and translates each DMA
 * address through page tables of its own, chosen by the requester id
 * of the device that sent it.  Inix gives each device that is given DMA
 * memory a *domain*: a page table in which that memory, and nothing
 * else, is mapped, at its own physical address.  So a driver programs
 * its device with physical addresses as before, and a device (or a
 * driver gone wrong) that aims anywhere else is stopped, and reported.
 * Devices no driver has asked for are in no domain: the hardware blocks
 * their DMA altogether, except what the firmware says they still need
 * (iommu_reserve: a display engine scanning out its framebuffer, USB
 * keyboards emulated for the firmware).
 *
 * The drivers (VT-d and AMD-Vi, machine dependent) find their units in
 * the ACPI tables, set them up and register them; this file does the
 * rest: domains, their page tables, which unit translates for a device,
 * and fault reports.  It all runs under the kernel lock.
 *
 * A domain lives as long as the system: devices are few, and what
 * stays is a page table or two.  Pages taken away are flushed from the
 * unit's caches before iommu_unmap returns, so the caller may reuse them.
 */
#include <sys/iommu.h>
#include <sys/kernel.h>
#include <sys/kmem.h>
#include <sys/systm.h>
#include <dev/iommu/iommuvar.h>
#include <vm/vm.h>
#include <vm/vm_phys.h>
#include <machine/cpufunc.h>
#include <lib/libkern/libkern.h>

#define PTE_ADDR 0x000ffffffffff000ull

#define MAX_PCI 512

static struct iommu_unit *units;
static struct iommu_domain *domains;
struct iommu_pci iommu_pci[MAX_PCI];
int iommu_npci;

void iommu_dev_name(uint32_t dev, char buf[16])
{
	snprintf(buf, 16, "%02x:%02x.%x", (dev >> 8) & 0xff, (dev >> 3) & 0x1f, dev & 7);
}

void iommu_register(struct iommu_unit *u)
{
	struct iommu_unit **up = &units;
	while (*up)
		up = &(*up)->next;
	u->next = NULL;
	u->next_domain = 1;
	*up = u;
}

void iommu_sync(const struct iommu_unit *u, const volatile void *p, size_t len)
{
	if (u->coherent || !len)
		return;
	uintptr_t a = ALIGN_DOWN((uintptr_t)p, 64), end = (uintptr_t)p + len;
	__asm__ volatile("mfence" ::: "memory");
	for (; a < end; a += 64)
		__asm__ volatile("clflush (%0)" : : "r"(a) : "memory");
	__asm__ volatile("mfence" ::: "memory");
}

/* The unit that translates for dev, or NULL. */
static struct iommu_unit *unit_of(uint32_t dev)
{
	for (struct iommu_unit *u = units; u; u = u->next)
		if (u->segment == dev >> 16 && u->ops->covers(u, dev))
			return u;
	return NULL;
}

int iommu_kind(void)
{
	return units ? units->kind : IOMMU_NONE;
}

bool iommu_confines(uint32_t dev)
{
	return unit_of(dev) != NULL;
}

/* ------------------------------------------------------------- domains */

static struct iommu_domain *find_domain(struct iommu_unit *u, uint32_t dev)
{
	for (struct iommu_domain *d = domains; d; d = d->next)
		if (d->unit == u)
			for (int i = 0; i < d->ndevs; i++)
				if (d->devs[i] == dev)
					return d;
	return NULL;
}

/*
 * dev's domain, made if need be.  Devices whose DMA may arrive under
 * the same requester id (an alias, behind a bridge) can't be told
 * apart, so they share one.
 */
static struct iommu_domain *domain_of(uint32_t dev, bool create)
{
	struct iommu_unit *u = unit_of(dev);
	if (!u)
		return NULL;
	struct iommu_domain *d = find_domain(u, dev);
	if (d || !create)
		return d;

	uint32_t ids[IOMMU_ALIASES];
	int n = u->ops->aliases(u, dev, ids, IOMMU_ALIASES);
	for (int i = 1; i < n && !d; i++)
		d = find_domain(u, ids[i]);
	if (!d) {
		if (u->next_domain >= u->ndomains) {
			printf("iommu: %s: out of domains\n", u->name);
			return NULL;
		}
		paddr_t root = vm_phys_alloc_zeroed(0);
		if (!root || !(d = kmem_zalloc(sizeof(*d)))) {
			if (root)
				vm_phys_free(root, 0);
			return NULL;
		}
		iommu_sync(u, phys_to_virt(root), PAGE_SIZE);
		d->unit = u;
		d->id = u->next_domain++;
		d->root = root;
		d->next = domains;
		domains = d;
	}
	for (int i = 0; i < n; i++) {
		if (find_domain(u, ids[i]) == d)
			continue;
		if (d->ndevs == (int)ARRAY_SIZE(d->devs) || u->ops->attach(u, ids[i], d) < 0) {
			char name[16];
			iommu_dev_name(ids[i], name);
			log(LOG_ERR, "iommu: %s: cannot translate for %s\n", u->name, name);
			continue;
		}
		d->devs[d->ndevs++] = ids[i];
	}
	return find_domain(u, dev);
}

/* ---------------------------------------------------------- page tables */

/* The last-level entry for iova, making tables on the way if 'create'. */
static uint64_t *walk(struct iommu_domain *d, uint64_t iova, bool create)
{
	struct iommu_unit *u = d->unit;
	uint64_t *table = phys_to_virt(d->root);

	for (unsigned level = u->levels; level > 1; level--) {
		uint64_t *e = &table[(iova >> (PAGE_SHIFT + 9 * (level - 1))) & 511];
		if (!(*e & 1)) {
			if (!create)
				return NULL;
			paddr_t pa = vm_phys_alloc_zeroed(0);
			if (!pa)
				return NULL;
			iommu_sync(u, phys_to_virt(pa), PAGE_SIZE);
			*e = u->ops->pte(pa, level, false, IOMMU_READ | IOMMU_WRITE);
			iommu_sync(u, e, sizeof(*e));
		}
		table = phys_to_virt(*e & PTE_ADDR);
	}
	return &table[(iova >> PAGE_SHIFT) & 511];
}

static bool reachable(const struct iommu_domain *d, paddr_t pa, size_t size)
{
	uint64_t top = 1ull << (PAGE_SHIFT + 9 * d->unit->levels);
	return size <= top && pa <= top - size;
}

static void unmap_range(struct iommu_domain *d, paddr_t pa, size_t size)
{
	for (size_t off = 0; off < size; off += PAGE_SIZE) {
		uint64_t *e = walk(d, pa + off, false);
		if (e && *e) {
			*e = 0;
			iommu_sync(d->unit, e, sizeof(*e));
		}
	}
}

static int map_range(struct iommu_domain *d, paddr_t pa, size_t size, int prot)
{
	if (!reachable(d, pa, size))
		return -ENOMEM;         /* (above what its tables reach) */
	for (size_t off = 0; off < size; off += PAGE_SIZE) {
		uint64_t *e = walk(d, pa + off, true);
		if (!e) {
			unmap_range(d, pa, off);
			return -ENOMEM;
		}
		*e = d->unit->ops->pte(pa + off, 1, true, prot);
		iommu_sync(d->unit, e, sizeof(*e));
	}
	return 0;
}

static void reserve(uint32_t dev, paddr_t pa, size_t size, int prot)
{
	struct iommu_domain *d = domain_of(dev, true);
	char name[16];

	iommu_dev_name(dev, name);
	if (!d) {
		log(LOG_ERR, "iommu: cannot keep %#lx-%#lx for %s\n", pa, pa + size - 1, name);
		return;
	}
	paddr_t start = ALIGN_DOWN(pa, PAGE_SIZE);
	if (map_range(d, start, ALIGN_UP(pa + size, PAGE_SIZE) - start, prot) < 0)
		log(LOG_ERR, "iommu: cannot keep %#lx-%#lx for %s\n", pa, pa + size - 1, name);
	else
		d->unit->ops->flush(d->unit, d);
}

void iommu_reserve(uint32_t first, uint32_t last, paddr_t pa, size_t size, int prot)
{
	if (!size)
		return;
	if (first == last) {
		if (unit_of(first))
			reserve(first, pa, size, prot);
		return;
	}
	for (int i = 0; i < iommu_npci; i++)
		if (iommu_pci[i].dev >= first && iommu_pci[i].dev <= last &&
		    unit_of(iommu_pci[i].dev))
			reserve(iommu_pci[i].dev, pa, size, prot);
}

int iommu_map(uint32_t dev, paddr_t pa, size_t size)
{
	struct iommu_domain *d = domain_of(dev, true);
	if (!d)
		return unit_of(dev) ? -ENOMEM : -ENODEV;
	int err = map_range(d, pa, size, IOMMU_READ | IOMMU_WRITE);
	if (!err)
		d->unit->ops->flush(d->unit, d);    /* (some cache "not present" too) */
	return err;
}

void iommu_unmap(uint32_t dev, paddr_t pa, size_t size)
{
	struct iommu_domain *d = domain_of(dev, false);
	if (!d)
		return;
	unmap_range(d, pa, size);
	d->unit->ops->flush(d->unit, d);
}

/* ------------------------------------------------------------- reports */

void iommu_poll(void)
{
	for (struct iommu_unit *u = units; u; u = u->next)
		u->ops->poll(u);
}

/*
 * Say what is confined: the units, and any device (of segment 0, the one
 * the kernel can scan) that none of them translates for.
 */
static void report(void)
{
	if (!units) {
		printf("iommu: none: devices' DMA is not confined (DMA drivers are trusted)\n");
		return;
	}
	for (struct iommu_unit *u = units; u; u = u->next)
		printf("iommu: %s: %u-level tables, %u domains%s\n", u->name, u->levels,
		       u->ndomains - 1, u->coherent ? "" : ", not coherent");
	int uncovered = 0;
	for (int i = 0; i < iommu_npci; i++) {
		if (unit_of(iommu_pci[i].dev))
			continue;
		char name[16];
		iommu_dev_name(iommu_pci[i].dev, name);
		printf("iommu: %s is not confined\n", name);
		uncovered++;
	}
	printf("iommu: devices' DMA is confined%s\n", uncovered ? ", but for those above" : "");
}

/* Note the PCI functions there are (segment 0, through the configuration ports). */
static void scan(void)
{
	for (unsigned bus = 0; bus < 256; bus++) {
		for (unsigned dev = 0; dev < 32; dev++) {
			for (unsigned fn = 0; fn < 8; fn++) {
				uint32_t id = pci_cfg_read(bus, dev, fn, 0, 4);
				if ((id & 0xffff) == 0xffff) {
					if (fn == 0)
						break;  /* no device */
					continue;
				}
				uint8_t header = pci_cfg_read(bus, dev, fn, 0x0e, 1);
				if (iommu_npci < MAX_PCI)
					iommu_pci[iommu_npci++] = (struct iommu_pci){
						IOMMU_DEV(0, bus, dev, fn), header & 0x7f };
				/* Single-function devices answer for every function. */
				if (fn == 0 && !(header & 0x80))
					break;
			}
		}
	}
}

void iommu_init(void)
{
	scan();
	dmar_init();
	if (!units)
		amdvi_init();
	report();
}
