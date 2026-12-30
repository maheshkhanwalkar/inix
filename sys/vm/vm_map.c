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
	vs->vs_refs = 1;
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

/* A copy's object page for va (in r), or 0: none (not a copy, or past the end). */
static paddr_t obj_page(const struct vm_region *r, vaddr_t va)
{
	if (r->r_type != VMR_ANON || !r->r_obj)
		return 0;
	size_t i = r->r_objpage + (va - r->r_start) / PAGE_SIZE;
	return i < r->r_obj->mo_npages ? r->r_obj->mo_pages[i] : 0;
}

/* Is page pa at va the region's own (anonymous, not a copy's object page)? */
static bool owned(const struct vm_region *r, vaddr_t va, paddr_t pa)
{
	return r->r_type == VMR_ANON && pa != obj_page(r, va);
}

/* Unmap all pages of a region and release what it owns. */
static void region_release(struct vmspace *vs, struct vm_region *r)
{
	for (vaddr_t va = r->r_start; va < r->r_end; ) {
		paddr_t pa = pmap_remove(vs->vs_pmap, va);
		if (pa && owned(r, va, pa))
			vm_page_release(pa);    /* (freed with the last space to map it) */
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
	if (r->r_obj)
		kobj_unref(&r->r_obj->mo_kobj);    /* may free the pages */
	if (r->r_type != VMR_PHYS)
		vs->vs_size -= r->r_end - r->r_start;
	if ((r->r_charged || r->r_type == VMR_DMA) && vs->vs_domain)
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
	r->r_charged = true;
	vs->vs_size += size;            /* (region_release takes it all back) */
	return 0;                       /* (its pages come when touched: vm_fault) */
}

int vm_map_copy(struct vmspace *vs, vaddr_t *addr, struct memobj *m, size_t first,
		size_t size, int prot)
{
	size = ALIGN_UP(size, PAGE_SIZE);
	bool writable = prot & VM_PROT_WRITE;
	int err = writable ? charge(vs, size) : fits(vs, size) ? 0 : -ENOMEM;
	if (err)
		return err;
	struct vm_region *r = region_insert(vs, addr, size);
	if (!r) {
		if (writable && vs->vs_domain)
			domain_uncharge_mem(vs->vs_domain, size);
		return -EINVAL;
	}
	r->r_type = VMR_ANON;
	r->r_prot = prot;
	r->r_maxprot = VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE;
	r->r_charged = writable;
	r->r_obj = m;
	r->r_objpage = first;
	kobj_ref(&m->mo_kobj);
	vs->vs_size += size;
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

/* How a region's pages are mapped: a shared write-combining object's so (MEMOBJ_WC). */
static int region_cache(const struct vm_region *r)
{
	return r->r_type == VMR_SHARED && r->r_obj->mo_wc ? PMAP_WRITE_COMBINE : 0;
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
	r->r_objpage = first;
	kobj_ref(&m->mo_kobj);
	vs->vs_size += size;
	for (size_t off = 0; off < size; off += PAGE_SIZE) {
		paddr_t pa = m->mo_pages[first + off / PAGE_SIZE];
		if (pmap_enter(vs->vs_pmap, r->r_start + off, pa, prot, region_cache(r))) {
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
	if (r->r_type == VMR_ANON || r->r_type == VMR_SHARED)
		n->r_objpage += (at - r->r_start) / PAGE_SIZE;     /* (an object's) */
	if (r->r_obj)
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

/*
 * The pages of [addr, addr + size) let go (madvise's MADV_DONTNEED): an
 * anonymous region's are freed, to be zeroes again when touched (or a
 * copy's, its object's page again).  A shared one's stay: they are the
 * object's, and it is mapped whole.  All of it must be mapped (-ENOMEM),
 * and none of it device or DMA memory (-EINVAL), which stays as it is.
 */
int vm_discard(struct vmspace *vs, vaddr_t addr, size_t size)
{
	size = ALIGN_UP(size, PAGE_SIZE);
	if (!range_ok(addr, size))
		return -EINVAL;
	vaddr_t end = addr + size;
	for (vaddr_t va = addr; va < end; ) {
		struct vm_region *r = region_find(vs, va);
		if (!r)
			return -ENOMEM;
		if (r->r_type == VMR_PHYS || r->r_type == VMR_DMA)
			return -EINVAL;
		va = r->r_end;
	}
	for (vaddr_t va = addr; va < end; ) {
		struct vm_region *r = region_find(vs, va);
		vaddr_t stop = MIN(end, r->r_end);
		while (va < stop && r->r_type == VMR_ANON) {
			paddr_t pa = pmap_remove(vs->vs_pmap, va);
			if (pa && owned(r, va, pa))
				vm_page_release(pa);
			if (pa)
				vs->vs_resident -= PAGE_SIZE;
			va = pa ? va + PAGE_SIZE : pmap_next(vs->vs_pmap, va, stop);
		}
		va = stop;
	}
	pmap_update(vs->vs_pmap);
	return 0;
}

int vm_remap(struct vmspace *vs, vaddr_t addr, size_t oldsize, size_t newsize, vaddr_t *out)
{
	oldsize = ALIGN_UP(oldsize, PAGE_SIZE);
	newsize = ALIGN_UP(newsize, PAGE_SIZE);
	if (!IS_ALIGNED(addr, PAGE_SIZE) || !oldsize || !newsize || !range_ok(addr, oldsize))
		return -EINVAL;
	struct vm_region *r = region_find(vs, addr);
	if (!r || r->r_end < addr + oldsize)
		return -EFAULT;                 /* (not all mapped, or not one mapping) */
	*out = addr;
	if (newsize <= oldsize)
		return newsize < oldsize ? vm_unmap(vs, addr + newsize, oldsize - newsize) : 0;
	if (r->r_type != VMR_SHARED)
		return -ENOMEM;
	struct memobj *m = r->r_obj;
	size_t first = r->r_objpage + (addr - r->r_start) / PAGE_SIZE;
	if (first + newsize / PAGE_SIZE > m->mo_npages)
		return -EINVAL;                 /* (past the object's end) */
	vaddr_t to = 0;
	int err = vm_map_obj(vs, &to, m, first, newsize, r->r_prot, r->r_maxprot);
	if (err)
		return err;
	vm_unmap(vs, addr, oldsize);            /* (the new mapping holds the object) */
	*out = to;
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
	/* Read-only copies made writable are charged now: all, or none of them. */
	size_t more = 0;
	TAILQ_FOREACH(r, &vs->vs_regions, r_link) {
		if (r->r_start >= end)
			break;
		if (r->r_start >= addr && r->r_type == VMR_ANON && !r->r_charged)
			more += r->r_end - r->r_start;
	}
	if ((prot & VM_PROT_WRITE) && more && vs->vs_domain &&
	    (err = domain_charge_mem(vs->vs_domain, more)))
		return err;
	TAILQ_FOREACH(r, &vs->vs_regions, r_link) {
		if (r->r_start >= end)
			break;
		if (r->r_start < addr)
			continue;
		if ((prot & VM_PROT_WRITE) && r->r_type == VMR_ANON)
			r->r_charged = true;
		r->r_prot = prot;
		for (vaddr_t va = r->r_start; va < r->r_end; ) {
			paddr_t pa;
			if (!pmap_extract(vs->vs_pmap, va, &pa, NULL)) {
				va = pmap_next(vs->vs_pmap, va, r->r_end);
				continue;
			}
			/* (A page shared copy-on-write is written only once copied.) */
			bool shared = r->r_type == VMR_ANON &&
				      (!owned(r, va, pa) || vm_page_shared(pa));
			pmap_protect(vs->vs_pmap, va, shared ? prot & ~VM_PROT_WRITE : prot);
			va += PAGE_SIZE;
		}
	}
	pmap_update(vs->vs_pmap);
	return 0;
}

/*
 * One region of the parent's, in the child: anonymous memory shared copy
 * on write (pages not touched yet stay so in both), a memory object's
 * pages shared as they are.
 */
static int fork_region(struct vmspace *child, struct vmspace *parent, struct vm_region *pr)
{
	size_t size = pr->r_end - pr->r_start;
	vaddr_t addr = pr->r_start;
	struct vm_region *r;
	int err;

	if (pr->r_charged) {
		if ((err = charge(child, size)))
			return err;
		if (!(r = region_insert(child, &addr, size))) {
			if (child->vs_domain)
				domain_uncharge_mem(child->vs_domain, size);
			return -ENOMEM;
		}
	} else {
		if (!fits(child, size) || !(r = region_insert(child, &addr, size)))
			return -ENOMEM;
	}
	if (pr->r_obj)
		kobj_ref(&pr->r_obj->mo_kobj);
	r->r_type = pr->r_type;
	r->r_prot = pr->r_prot;
	r->r_maxprot = pr->r_maxprot;
	r->r_obj = pr->r_obj;
	r->r_objpage = pr->r_objpage;
	r->r_charged = pr->r_charged;
	child->vs_size += size;         /* (from here, region_release undoes it all) */

	paddr_t pa;
	for (vaddr_t va = pr->r_start; va < pr->r_end; va += PAGE_SIZE) {
		if (!pmap_extract(parent->vs_pmap, va, &pa, NULL)) {
			va = pmap_next(parent->vs_pmap, va, pr->r_end) - PAGE_SIZE;
			continue;
		}
		int prot = r->r_prot;
		if (r->r_type == VMR_ANON && !owned(r, va, pa)) {
			prot &= ~VM_PROT_WRITE;         /* (the object's page, as in the parent) */
		} else if (r->r_type == VMR_ANON) {
			if (vm_page_share(pa)) {
				prot &= ~VM_PROT_WRITE;
				pmap_protect(parent->vs_pmap, va, prot);
			} else {
				/* (Shared too widely to count: a copy of its own.) */
				paddr_t copy = vm_phys_alloc(0);
				if (!copy)
					return -ENOMEM;
				memcpy(phys_to_virt(copy), phys_to_virt(pa), PAGE_SIZE);
				pa = copy;
			}
		}
		if (pmap_enter(child->vs_pmap, va, pa, prot, region_cache(r))) {
			if (owned(r, va, pa))
				vm_page_release(pa);
			return -ENOMEM;
		}
		child->vs_resident += PAGE_SIZE;
	}
	return 0;
}

int vmspace_fork(struct vmspace *child, struct vmspace *parent)
{
	struct vm_region *r;
	int err = 0;

	TAILQ_FOREACH(r, &parent->vs_regions, r_link) {
		if (r->r_type == VMR_DMA || r->r_type == VMR_PHYS)
			continue;               /* (a device is one process's) */
		if ((err = fork_region(child, parent, r)))
			break;
	}
	/* The parent's pages are read-only now, everywhere it runs. */
	pmap_update(parent->vs_pmap);
	return err;
}

bool vm_copy_source(struct vmspace *vs, vaddr_t va, size_t len, struct memobj **m,
		    size_t *page)
{
	struct vm_region *r = region_find(vs, va);
	if (!r || r->r_type != VMR_ANON || !r->r_obj || r->r_charged || !len ||
	    len > r->r_end - va)
		return false;
	*m = r->r_obj;
	*page = r->r_objpage + (va - r->r_start) / PAGE_SIZE;
	return true;
}

/* Is va in anonymous memory, its space's own (not a memory object's)? */
bool vm_is_anon(struct vmspace *vs, vaddr_t va)
{
	struct vm_region *r = region_find(vs, va);
	return r && r->r_type == VMR_ANON;
}

void vmspace_release(struct vmspace *vs)
{
	struct vm_region *r;
	if (--vs->vs_refs > 0)
		return;
	while ((r = TAILQ_FIRST(&vs->vs_regions)))
		region_release(vs, r);
	pmap_destroy(vs->vs_pmap);
	kmem_free(vs, sizeof(*vs));
}

/* ------------------------------------------- demand zero, copy on write */

/*
 * Anonymous page pa, at va in r, is to be written: if another space maps
 * it too (fork), or it is a copy's object page, it becomes a copy of our
 * own; if not (any more), it is ours already, and only needs the
 * region's protection back.
 */
static int unshare(struct vmspace *vs, struct vm_region *r, vaddr_t va, paddr_t pa)
{
	bool objs = !owned(r, va, pa);
	if (objs || vm_page_shared(pa)) {
		paddr_t copy = vm_phys_alloc(0);
		if (!copy)
			return -ENOMEM;
		memcpy(phys_to_virt(copy), phys_to_virt(pa), PAGE_SIZE);
		pmap_remove(vs->vs_pmap, va);
		if (pmap_enter(vs->vs_pmap, va, copy, r->r_prot, 0)) {
			pmap_enter(vs->vs_pmap, va, pa, r->r_prot & ~VM_PROT_WRITE, 0);
			vm_phys_free(copy, 0);
			return -ENOMEM;
		}
		if (!objs)
			vm_page_release(pa);
	} else {
		pmap_protect(vs->vs_pmap, va, r->r_prot);
	}
	/* Our other threads must not go on reading the page the other space keeps. */
	pmap_update(vs->vs_pmap);
	return 0;
}

/* force: whatever the region's protection (loading programs). */
static int fault(struct vmspace *vs, vaddr_t va, int access, bool force)
{
	paddr_t pa;
	int prot;

	va = ALIGN_DOWN(va, PAGE_SIZE);
	struct vm_region *r = va < USER_TOP ? region_find(vs, va) : NULL;
	if (!r)
		return -EFAULT;
	if (r->r_type != VMR_ANON || (!force && (!r->r_prot || (access & ~r->r_prot))))
		return -EACCES;         /* (the others are mapped whole: not for this access) */
	if (pmap_extract(vs->vs_pmap, va, &pa, &prot)) {
		if ((access & VM_PROT_WRITE) && (!(prot & VM_PROT_WRITE) || vm_page_shared(pa)))
			return unshare(vs, r, va, pa);
		return 0;               /* (another thread got there first) */
	}
	paddr_t opa = obj_page(r, va);
	if (opa && !(access & VM_PROT_WRITE)) {
		/* A copy's page, read: the object's, until written. */
		if (pmap_enter(vs->vs_pmap, va, opa, r->r_prot & ~VM_PROT_WRITE, 0))
			return -ENOMEM;
		vs->vs_resident += PAGE_SIZE;
		return 0;
	}
	pa = opa ? vm_phys_alloc(0) : vm_phys_alloc_zeroed(0);
	if (!pa)
		return -ENOMEM;
	if (opa)
		memcpy(phys_to_virt(pa), phys_to_virt(opa), PAGE_SIZE);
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
 * map) pointer and how many bytes are contiguous from there, and
 * whether the page is mapped other than cached (cache, if not NULL:
 * write-combining or uncached).
 */
static int translate(struct vmspace *vs, vaddr_t va, bool write, bool force,
		     char **kva, size_t *avail, bool *cache)
{
	paddr_t pa;
	int prot, err;

	if (va >= USER_TOP)
		return -EFAULT;
	/* (A write to a page shared copy-on-write, or read-only, asks fault() too.) */
	if (!pmap_extract(vs->vs_pmap, va, &pa, &prot) ||
	    (write && (!(prot & VM_PROT_WRITE) || vm_page_shared(pa)))) {
		if ((err = fault(vs, va, write ? VM_PROT_WRITE : VM_PROT_READ, force)))
			return err == -ENOMEM ? err : -EFAULT;
		if (!pmap_extract(vs->vs_pmap, va, &pa, &prot))
			return -EFAULT;         /* (a region with no access, forced) */
	}
	*avail = PAGE_SIZE - (va & (PAGE_SIZE - 1));
	*kva = phys_to_virt(pa);
	if (cache)
		*cache = pmap_cache(vs->vs_pmap, va) != 0;
	return 0;
}

/*
 * The copy goes through the direct map, which is cached.  A user page
 * mapped write-combining or uncached (a framebuffer, a cursor's image:
 * what a device reads from memory, not the caches) has its lines
 * flushed: a source's before, as the CPU may have fetched them ahead of
 * its writers; a destination's before too (lest stale bytes be written
 * back with the new) and after, so that the copy is in memory.
 */
static int copy(struct vmspace *dst, vaddr_t dva, struct vmspace *src, vaddr_t sva,
		size_t len, bool check_write)
{
	while (len) {
		size_t davail = len, savail = len;
		char *d = (char *)dva, *s = (char *)sva;
		bool dflush = false, sflush = false;
		int err;
		if (dst && (err = translate(dst, dva, true, !check_write, &d, &davail, &dflush)))
			return err;
		if (src && (err = translate(src, sva, false, false, &s, &savail, &sflush)))
			return err;
		size_t n = MIN(len, MIN(davail, savail));
		if (sflush)
			pmap_flush_phys(virt_to_phys(s), n);
		if (dflush)
			pmap_flush_phys(virt_to_phys(d), n);
		memcpy(d, s, n);
		if (dflush)
			pmap_flush_phys(virt_to_phys(d), n);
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

int vm_copy_core(struct vmspace *dst, vaddr_t dva, struct vmspace *src, vaddr_t sva, size_t len)
{
	static const char zeroes[PAGE_SIZE];

	while (len) {
		struct vm_region *r = sva < USER_TOP ? region_find(src, sva) : NULL;
		paddr_t pa;
		const char *page = zeroes;
		if (!r)
			return -EFAULT;
		if (r->r_type == VMR_PHYS || r->r_type == VMR_DMA)
			return -EACCES;
		/* Mapped, or a copy's page of its object not read yet; else zeroes. */
		if (pmap_extract(src->vs_pmap, sva, &pa, NULL) ||
		    (pa = obj_page(r, ALIGN_DOWN(sva, PAGE_SIZE))))
			page = phys_to_virt(ALIGN_DOWN(pa, PAGE_SIZE));
		size_t off = sva & (PAGE_SIZE - 1), n = MIN(len, PAGE_SIZE - off);
		int err = vm_copy(dst, dva, NULL, (vaddr_t)(page + off), n);
		if (err)
			return err;
		dva += n;
		sva += n;
		len -= n;
	}
	return 0;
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
		int err = translate(curproc->p_vmspace, va + i, false, false, &s, &avail, NULL);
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
