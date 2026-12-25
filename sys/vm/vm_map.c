/* User address space regions (see vm_map.h). */
#include <sys/errno.h>
#include <sys/iommu.h>
#include <sys/kmem.h>
#include <sys/memobj.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <vm/pmap.h>
#include <vm/vm.h>
#include <vm/vm_map.h>
#include <vm/vm_phys.h>
#include <lib/libkern/libkern.h>

struct vmspace *vmspace_create(void)
{
	struct vmspace *vs = kmem_zalloc(sizeof(*vs));
	if (!vs)
		return NULL;
	vs->vs_pmap = pmap_create();
	if (!vs->vs_pmap) {
		kmem_free(vs, sizeof(*vs));
		return NULL;
	}
	TAILQ_INIT(&vs->vs_regions);
	vs->vs_maxsize = SIZE_MAX;
	return vs;
}

/* Would size bytes more stay within the space's limit (RLIMIT_AS)? */
static bool fits(const struct vmspace *vs, size_t size)
{
	return vs->vs_size + size <= vs->vs_maxsize;
}

/*
 * Charge size bytes of the space's own memory (anon and DMA) to its
 * domain, if it has one and they fit: 0, or -ENOMEM.  (Memory objects'
 * are charged where they are made, not where they are mapped.)
 */
static int charge(struct vmspace *vs, size_t size)
{
	if (!fits(vs, size))
		return -ENOMEM;
	return vs->vs_domain ? domain_charge_mem(vs->vs_domain, size) : 0;
}

static bool range_ok(vaddr_t addr, size_t size)
{
	return size && IS_ALIGNED(addr, PAGE_SIZE) && IS_ALIGNED(size, PAGE_SIZE) &&
	       addr >= USER_BASE && addr < USER_TOP && size <= USER_TOP - addr;
}

/*
 * Reserve [*addr, *addr + size) in the region list, choosing the address
 * first-fit from USER_MMAP_BASE if *addr is 0.  Returns the new region.
 */
static struct vm_region *region_insert(struct vmspace *vs, vaddr_t *addr, size_t size)
{
	struct vm_region *r, *after = NULL;

	if (*addr == 0) {
		vaddr_t cand = USER_MMAP_BASE;
		TAILQ_FOREACH(r, &vs->vs_regions, r_link) {
			if (r->r_end <= cand)
				continue;
			if (r->r_start >= cand + size)
				break;
			cand = r->r_end;
		}
		*addr = cand;
	}
	if (!range_ok(*addr, size))
		return NULL;

	/* Find the insertion point and check for overlaps. */
	TAILQ_FOREACH(r, &vs->vs_regions, r_link) {
		if (r->r_start >= *addr + size)
			break;
		if (r->r_end > *addr)
			return NULL;            /* overlap */
		after = r;
	}

	struct vm_region *n = kmem_zalloc(sizeof(*n));
	if (!n)
		return NULL;
	n->r_start = *addr;
	n->r_end = *addr + size;
	if (after)
		TAILQ_INSERT_AFTER(&vs->vs_regions, after, n, r_link);
	else
		TAILQ_INSERT_HEAD(&vs->vs_regions, n, r_link);
	return n;
}

/* The region holding va, or NULL. */
static struct vm_region *region_find(struct vmspace *vs, vaddr_t va)
{
	struct vm_region *r;
	TAILQ_FOREACH(r, &vs->vs_regions, r_link) {
		if (r->r_start > va)
			break;
		if (va < r->r_end)
			return r;
	}
	return NULL;
}

/* Unmap all pages of a region and release what it owns. */
static void region_release(struct vmspace *vs, struct vm_region *r)
{
	for (vaddr_t va = r->r_start; va < r->r_end; ) {
		paddr_t pa = pmap_remove(vs->vs_pmap, va);
		if (pa && r->r_type == VMR_ANON)
			vm_phys_free(pa, 0);
		if (pa && r->r_type != VMR_PHYS)
			vs->vs_resident -= PAGE_SIZE;
		va = pa ? va + PAGE_SIZE : pmap_next(vs->vs_pmap, va, r->r_end);
	}
	pmap_update(vs->vs_pmap);
	if (r->r_type == VMR_DMA) {
		/* The device first: it must not reach the pages once they are someone else's. */
		iommu_unmap(r->r_dev, r->r_phys, r->r_end - r->r_start);
		vm_phys_free(r->r_phys, r->r_order);
	}
	if (r->r_type == VMR_SHARED && r->r_obj)
		kobj_unref(&r->r_obj->mo_kobj);    /* may free the pages */
	if (r->r_type != VMR_PHYS)
		vs->vs_size -= r->r_end - r->r_start;
	if ((r->r_type == VMR_ANON || r->r_type == VMR_DMA) && vs->vs_domain)
		domain_uncharge_mem(vs->vs_domain, r->r_end - r->r_start);
	TAILQ_REMOVE(&vs->vs_regions, r, r_link);
	kmem_free(r, sizeof(*r));
}

int vm_map_anon(struct vmspace *vs, vaddr_t *addr, size_t size, int prot)
{
	size = ALIGN_UP(size, PAGE_SIZE);
	int err = charge(vs, size);
	if (err)
		return err;
	struct vm_region *r = region_insert(vs, addr, size);
	if (!r) {
		if (vs->vs_domain)
			domain_uncharge_mem(vs->vs_domain, size);
		return -EINVAL;
	}
	r->r_type = VMR_ANON;
	r->r_prot = prot;
	r->r_maxprot = VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE;
	vs->vs_size += size;            /* (region_release takes it all back) */
	return 0;                       /* (its pages come when touched: vm_fault) */
}

int vm_map_phys(struct vmspace *vs, vaddr_t *addr, paddr_t pa, size_t size,
		int prot, int cache)
{
	size = ALIGN_UP(size, PAGE_SIZE);
	if (!IS_ALIGNED(pa, PAGE_SIZE))
		return -EINVAL;
	struct vm_region *r = region_insert(vs, addr, size);
	if (!r)
		return -EINVAL;
	r->r_type = VMR_PHYS;
	r->r_prot = r->r_maxprot = prot;
	r->r_phys = pa;
	for (size_t off = 0; off < size; off += PAGE_SIZE) {
		if (pmap_enter(vs->vs_pmap, r->r_start + off, pa + off, prot, cache)) {
			region_release(vs, r);
			return -ENOMEM;
		}
	}
	return 0;
}

int vm_map_dma(struct vmspace *vs, vaddr_t *addr, size_t size, uint32_t dev, paddr_t *pa)
{
	size = ALIGN_UP(size, PAGE_SIZE);
	int err = charge(vs, size);
	if (err)
		return err;
	unsigned order = vm_phys_order(size);
	paddr_t phys = vm_phys_alloc_zeroed(order);
	struct vm_region *r = phys ? region_insert(vs, addr, size) : NULL;
	if (r && (err = iommu_map(dev, phys, size)) < 0 && err != -ENODEV) {
		TAILQ_REMOVE(&vs->vs_regions, r, r_link);
		kmem_free(r, sizeof(*r));
		r = NULL;
	}
	if (!r) {
		if (phys)
			vm_phys_free(phys, order);
		if (vs->vs_domain)
			domain_uncharge_mem(vs->vs_domain, size);
		return !phys || err ? -ENOMEM : -EINVAL;
	}
	r->r_dev = dev;
	r->r_type = VMR_DMA;
	r->r_prot = r->r_maxprot = VM_PROT_READ | VM_PROT_WRITE;
	r->r_phys = phys;
	r->r_order = order;
	vs->vs_size += size;
	for (size_t off = 0; off < size; off += PAGE_SIZE) {
		if (pmap_enter(vs->vs_pmap, r->r_start + off, phys + off, r->r_prot, 0)) {
			region_release(vs, r);
			return -ENOMEM;
		}
		vs->vs_resident += PAGE_SIZE;
	}
	*pa = phys;
	return 0;
}

int vm_map_obj(struct vmspace *vs, vaddr_t *addr, struct memobj *m, size_t first,
	       size_t size, int prot, int maxprot)
{
	if (!fits(vs, size))
		return -ENOMEM;
	struct vm_region *r = region_insert(vs, addr, size);
	if (!r)
		return -EINVAL;
	r->r_type = VMR_SHARED;
	r->r_prot = prot;
	r->r_maxprot = maxprot;
	r->r_obj = m;
	kobj_ref(&m->mo_kobj);
	vs->vs_size += size;
	for (size_t off = 0; off < size; off += PAGE_SIZE) {
		paddr_t pa = m->mo_pages[first + off / PAGE_SIZE];
		if (pmap_enter(vs->vs_pmap, r->r_start + off, pa, prot, 0)) {
			region_release(vs, r);
			return -ENOMEM;
		}
		vs->vs_resident += PAGE_SIZE;
	}
	return 0;
}

/*
 * Split r at 'at' (inside it, page aligned): r keeps what is below, a
 * new region the rest.  Returns 0 or -ENOMEM.
 */
static int region_split(struct vmspace *vs, struct vm_region *r, vaddr_t at)
{
	KASSERT(at > r->r_start && at < r->r_end && r->r_type != VMR_DMA);
	struct vm_region *n = kmem_zalloc(sizeof(*n));
	if (!n)
		return -ENOMEM;
	*n = *r;
	n->r_start = at;
	r->r_end = at;
	if (r->r_type == VMR_PHYS)
		n->r_phys += at - r->r_start;
	if (r->r_type == VMR_SHARED)
		kobj_ref(&r->r_obj->mo_kobj);
	TAILQ_INSERT_AFTER(&vs->vs_regions, r, n, r_link);
	return 0;
}

/*
 * Make [addr, end) a run of whole regions, splitting those that cross
 * its ends.  DMA memory cannot be split (-EINVAL).  A failure leaves at
 * most a region split in two, which is harmless.
 */
static int isolate(struct vmspace *vs, vaddr_t addr, vaddr_t end)
{
	struct vm_region *r;
	int err;

	TAILQ_FOREACH(r, &vs->vs_regions, r_link) {
		bool cuts = (r->r_start < addr && r->r_end > addr) ||
			    (r->r_start < end && r->r_end > end);
		if (cuts && r->r_type == VMR_DMA)
			return -EINVAL;
	}
	TAILQ_FOREACH(r, &vs->vs_regions, r_link) {
		if (r->r_start >= end)
			break;
		if (r->r_start < addr && r->r_end > addr && (err = region_split(vs, r, addr)))
			return err;
		/* (The upper part, if split, comes next and is checked for 'end'.) */
		if (r->r_start < end && r->r_end > end && (err = region_split(vs, r, end)))
			return err;
	}
	return 0;
}

int vm_unmap(struct vmspace *vs, vaddr_t addr, size_t size)
{
	size = ALIGN_UP(size, PAGE_SIZE);
	if (!range_ok(addr, size))
		return -EINVAL;
	vaddr_t end = addr + size;
	int err = isolate(vs, addr, end);
	if (err)
		return err;
	struct vm_region *r = TAILQ_FIRST(&vs->vs_regions), *next;
	for (; r && r->r_start < end; r = next) {
		next = TAILQ_NEXT(r, r_link);
		if (r->r_start >= addr)
			region_release(vs, r);
	}
	return 0;
}

int vm_protect(struct vmspace *vs, vaddr_t addr, size_t size, int prot)
{
	struct vm_region *r;

	size = ALIGN_UP(size, PAGE_SIZE);
	if (!range_ok(addr, size))
		return -EINVAL;
	vaddr_t end = addr + size, next = addr;
	TAILQ_FOREACH(r, &vs->vs_regions, r_link) {
		if (r->r_end <= addr)
			continue;
		if (r->r_start >= end)
			break;
		if (r->r_start > next)
			return -ENOMEM;         /* a hole */
		if (prot & ~r->r_maxprot)
			return -EACCES;
		next = r->r_end;
	}
	if (next < end)
		return -ENOMEM;
	int err = isolate(vs, addr, end);
	if (err)
		return err;
	TAILQ_FOREACH(r, &vs->vs_regions, r_link) {
		if (r->r_start >= end)
			break;
		if (r->r_start < addr)
			continue;
		r->r_prot = prot;
		for (vaddr_t va = r->r_start; va < r->r_end; )
			va = pmap_protect(vs->vs_pmap, va, prot) ? va + PAGE_SIZE
				: pmap_next(vs->vs_pmap, va, r->r_end);
	}
	pmap_update(vs->vs_pmap);
	return 0;
}

void vmspace_destroy(struct vmspace *vs)
{
	struct vm_region *r;
	while ((r = TAILQ_FIRST(&vs->vs_regions)))
		region_release(vs, r);
	pmap_destroy(vs->vs_pmap);
	kmem_free(vs, sizeof(*vs));
}

/* ------------------------------------------------------- demand zero */

/* force: whatever the region's protection (loading programs). */
static int fault(struct vmspace *vs, vaddr_t va, int access, bool force)
{
	va = ALIGN_DOWN(va, PAGE_SIZE);
	struct vm_region *r = va < USER_TOP ? region_find(vs, va) : NULL;
	if (!r)
		return -EFAULT;
	if (r->r_type != VMR_ANON || (!force && (!r->r_prot || (access & ~r->r_prot))))
		return -EACCES;         /* (the others are mapped whole: not for this access) */
	if (pmap_extract(vs->vs_pmap, va, NULL, NULL))
		return 0;               /* (another thread got there first) */
	paddr_t pa = vm_phys_alloc_zeroed(0);
	if (!pa)
		return -ENOMEM;
	if (pmap_enter(vs->vs_pmap, va, pa, r->r_prot, 0)) {
		vm_phys_free(pa, 0);
		return -ENOMEM;
	}
	/* (Not-present entries are never in a TLB: nothing to flush.) */
	vs->vs_resident += PAGE_SIZE;
	return 0;
}

int vm_fault(struct vmspace *vs, vaddr_t va, int access)
{
	return fault(vs, va, access, false);
}

/* ---------------------------------------------------------------- copy */

/*
 * Translate a user address for access, filling in a page not touched
 * yet.  force: write even to read-only memory.  Gives a kernel (direct
 * map) pointer and how many bytes are contiguous from there.
 */
static int translate(struct vmspace *vs, vaddr_t va, bool write, bool force,
		     char **kva, size_t *avail)
{
	paddr_t pa;
	int prot, err;

	if (va >= USER_TOP)
		return -EFAULT;
	if (!pmap_extract(vs->vs_pmap, va, &pa, &prot)) {
		if ((err = fault(vs, va, write ? VM_PROT_WRITE : VM_PROT_READ, force)))
			return err == -ENOMEM ? err : -EFAULT;
		if (!pmap_extract(vs->vs_pmap, va, &pa, &prot))
			return -EFAULT;         /* (a region with no access, forced) */
	}
	if (write && !force && !(prot & VM_PROT_WRITE))
		return -EFAULT;
	*avail = PAGE_SIZE - (va & (PAGE_SIZE - 1));
	*kva = phys_to_virt(pa);
	return 0;
}

static int copy(struct vmspace *dst, vaddr_t dva, struct vmspace *src, vaddr_t sva,
		size_t len, bool check_write)
{
	while (len) {
		size_t davail = len, savail = len;
		char *d = (char *)dva, *s = (char *)sva;
		int err;
		if (dst && (err = translate(dst, dva, true, !check_write, &d, &davail)))
			return err;
		if (src && (err = translate(src, sva, false, false, &s, &savail)))
			return err;
		size_t n = MIN(len, MIN(davail, savail));
		memcpy(d, s, n);
		dva += n;
		sva += n;
		len -= n;
	}
	return 0;
}

int vm_copy(struct vmspace *dst, vaddr_t dva, struct vmspace *src, vaddr_t sva, size_t len)
{
	return copy(dst, dva, src, sva, len, true);
}

int vm_copy_init(struct vmspace *dst, vaddr_t dva, struct vmspace *src, vaddr_t sva, size_t len)
{
	return copy(dst, dva, src, sva, len, false);
}

int copyin(const void *uaddr, void *kaddr, size_t len)
{
	return vm_copy(NULL, (vaddr_t)kaddr, curproc->p_vmspace, (vaddr_t)uaddr, len);
}

int copyout(const void *kaddr, void *uaddr, size_t len)
{
	return vm_copy(curproc->p_vmspace, (vaddr_t)uaddr, NULL, (vaddr_t)kaddr, len);
}

int copyinstr(const void *uaddr, char *kaddr, size_t len)
{
	vaddr_t va = (vaddr_t)uaddr;
	for (size_t i = 0; i < len; ) {
		size_t avail;
		char *s;
		int err = translate(curproc->p_vmspace, va + i, false, false, &s, &avail);
		if (err)
			return err;
		for (; avail && i < len; avail--, i++, s++) {
			kaddr[i] = *s;
			if (!*s)
				return 0;
		}
	}
	return -ENAMETOOLONG;
}
