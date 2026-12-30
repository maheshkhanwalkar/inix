/* Memory objects (see <sys/memobj.h>) and their system calls. */
#include <sys/devres.h>
#include <sys/errno.h>
#include <sys/iommu.h>
#include <sys/kmem.h>
#include <sys/memobj.h>
#include <sys/proc.h>
#include <sys/sysproto.h>
#include <sys/systm.h>
#include <vm/pmap.h>
#include <vm/vm.h>
#include <vm/vm_map.h>
#include <vm/vm_phys.h>
#include <machine/frame.h>
#include <lib/libkern/libkern.h>

/* Discardable objects, and where the clock's hand is among them. */
static LIST_HEAD(, memobj) dlist = LIST_HEAD_INITIALIZER;
static struct memobj *hand;
static size_t discard_pages;            /* the pages they may hold */
static size_t cached_pages;             /* ... and hold now */

void memobj_free(struct kobj *o)
{
	struct memobj *m = (struct memobj *)o;
	for (size_t i = 0; i < m->mo_npages; i++) {
		if (!m->mo_pages[i])
			continue;
		if (m->mo_dma)          /* (the device's first: the unit's caches flushed) */
			iommu_unmap(m->mo_dev, m->mo_pages[i], PAGE_SIZE);
		vm_phys_free(m->mo_pages[i] & ~(paddr_t)MO_REF, 0);
	}
	if (m->mo_discardable) {
		for (size_t i = 0; i < m->mo_npages; i++)
			cached_pages -= m->mo_pages[i] != 0;
		if (hand == m)
			hand = LIST_NEXT(m, mo_dlink);
		LIST_REMOVE(m, mo_dlink);
		discard_pages -= m->mo_npages;
	}
	if (m->mo_domain) {
		domain_uncharge_mem(m->mo_domain, m->mo_npages * PAGE_SIZE);
		domain_put(m->mo_domain);
	}
	kmem_free(m->mo_pages, m->mo_npages * sizeof(paddr_t));
	kmem_free(m, sizeof(*m));
}

/*
 * A new object, charged to our domain (and keeping it) as long as it
 * is.  A discardable one starts with no pages.
 */
static struct memobj *memobj_alloc(size_t size, bool discardable)
{
	struct domain *d = curproc->p_domain;
	if (domain_charge_mem(d, size))
		return NULL;
	struct memobj *m = kmem_zalloc(sizeof(*m));
	if (!m) {
		domain_uncharge_mem(d, size);
		return NULL;
	}
	m->mo_kobj.ko_type = KOBJ_MEMOBJ;
	m->mo_npages = size / PAGE_SIZE;
	m->mo_domain = d;
	d->d_refs++;
	if (!(m->mo_pages = kmem_zalloc(m->mo_npages * sizeof(paddr_t)))) {
		m->mo_npages = 0;
		memobj_free(&m->mo_kobj);
		return NULL;
	}
	if (discardable) {
		m->mo_discardable = true;
		LIST_INSERT_HEAD(&dlist, m, mo_dlink);
		discard_pages += m->mo_npages;
		return m;
	}
	for (size_t i = 0; i < m->mo_npages; i++) {
		if (!(m->mo_pages[i] = vm_phys_alloc_zeroed(0))) {
			memobj_free(&m->mo_kobj);
			return NULL;
		}
	}
	return m;
}

/*
 * Give device dev the object's pages.  As for vm_alloc_dma: where an
 * IOMMU confines the device, its resource is permission enough; where
 * none does, the device reaches all memory anyway, and only a process
 * with driver rights may have DMA memory.
 */
static int memobj_map_dma(struct memobj *m, uint32_t dev)
{
	if (!iommu_confines(dev) && !(curproc->p_flags & P_DRIVER))
		return -EPERM;
	m->mo_dma = true;
	m->mo_dev = dev;
	for (size_t i = 0; i < m->mo_npages; i++) {
		int err = iommu_map(dev, m->mo_pages[i], PAGE_SIZE);
		if (err < 0 && err != -ENODEV) {
			while (i-- > 0)
				iommu_unmap(dev, m->mo_pages[i], PAGE_SIZE);
			m->mo_dma = false;
			return err;
		}
	}
	return 0;
}

/*
 * (size, flags, device) -> handle to a new object of that many bytes
 * (rounded up to pages); flags: MEMOBJ_DISCARDABLE, or MEMOBJ_DMA with
 * the PCI function's device resource (and MEMOBJ_WC).
 */
long sys_memobj_create(struct trap_frame *f)
{
	size_t size = frame_arg(f, 0);
	unsigned flags = frame_arg(f, 1);
	bool discardable = flags & MEMOBJ_DISCARDABLE, dma = flags & MEMOBJ_DMA;
	bool wc = flags & MEMOBJ_WC;
	uint32_t dev = 0;
	int err;
	if (size == 0 || size > (discardable ? MEMOBJ_DISCARD_MAX : MEMOBJ_MAX) ||
	    (flags & ~(MEMOBJ_DISCARDABLE | MEMOBJ_DMA | MEMOBJ_WC)) || (discardable && dma) ||
	    (wc && !dma))
		return -EINVAL;
	if (dma && (err = devres_pci_function(frame_arg(f, 2), &dev)))
		return err;
	struct memobj *m = memobj_alloc(ALIGN_UP(size, PAGE_SIZE), discardable);
	if (!m)
		return -ENOMEM;
	if (dma && (err = memobj_map_dma(m, dev))) {
		memobj_free(&m->mo_kobj);
		return err;
	}
	if (wc) {
		/* (Zeroed through the direct map, cached: out of the caches, to memory.) */
		m->mo_wc = true;
		for (size_t i = 0; i < m->mo_npages; i++)
			pmap_flush_phys(m->mo_pages[i], PAGE_SIZE);
	}
	int h = handle_install(curproc, &m->mo_kobj, 0);
	if (h < 0)
		memobj_free(&m->mo_kobj);
	return h;
}

/*
 * (handle, size): make the object at least size bytes, the new pages
 * zeroed (as ftruncate makes a file longer).  It only grows: mappings of
 * it, in any process, keep the pages they have.  The handle must be one
 * that may write.
 */
long sys_memobj_resize(struct trap_frame *f)
{
	uint64_t badge;
	struct memobj *m = (struct memobj *)handle_get(curproc, frame_arg(f, 0), KOBJ_MEMOBJ,
						       &badge);
	size_t size = frame_arg(f, 1);
	if (!m)
		return -EBADF;
	if (badge & MEMOBJ_RDONLY)
		return -EPERM;
	if (size > MEMOBJ_MAX || m->mo_discardable || m->mo_dma)
		return -EINVAL;
	size_t n = ALIGN_UP(size, PAGE_SIZE) / PAGE_SIZE;
	if (n <= m->mo_npages)
		return 0;
	size_t more = (n - m->mo_npages) * PAGE_SIZE;      /* (charged where it was made) */
	if (domain_charge_mem(m->mo_domain, more))
		return -ENOMEM;
	paddr_t *pages = kmem_zalloc(n * sizeof(paddr_t));
	if (!pages) {
		domain_uncharge_mem(m->mo_domain, more);
		return -ENOMEM;
	}
	for (size_t i = m->mo_npages; i < n; i++) {
		if (!(pages[i] = vm_phys_alloc_zeroed(0))) {
			while (--i >= m->mo_npages)
				vm_phys_free(pages[i], 0);
			kmem_free(pages, n * sizeof(paddr_t));
			domain_uncharge_mem(m->mo_domain, more);
			return -ENOMEM;
		}
	}
	memcpy(pages, m->mo_pages, m->mo_npages * sizeof(paddr_t));
	kmem_free(m->mo_pages, m->mo_npages * sizeof(paddr_t));
	m->mo_pages = pages;
	m->mo_npages = n;
	return 0;
}

/* (handle) -> the object's size in bytes. */
long sys_memobj_size(struct trap_frame *f)
{
	struct memobj *m = (struct memobj *)handle_get(curproc, frame_arg(f, 0), KOBJ_MEMOBJ, NULL);
	return m ? (long)(m->mo_npages * PAGE_SIZE) : -EBADF;
}

/*
 * (handle, offset, size, prot) -> address: map [offset, offset + size)
 * of the object, page aligned, readable and, unless the handle is
 * read-only (-EPERM), writable as prot says.  Never executable.
 */
long sys_vm_map_obj(struct trap_frame *f)
{
	uint64_t badge;
	struct memobj *m = (struct memobj *)handle_get(curproc, frame_arg(f, 0), KOBJ_MEMOBJ,
						       &badge);
	uint64_t off = frame_arg(f, 1), size = ALIGN_UP(frame_arg(f, 2), PAGE_SIZE);
	int prot = VM_PROT_READ | (frame_arg(f, 3) & VM_PROT_WRITE);
	vaddr_t addr = 0;

	if (!m)
		return -EBADF;
	if ((frame_arg(f, 3) & ~(VM_PROT_READ | VM_PROT_WRITE)) || m->mo_discardable)
		return -EINVAL;                 /* (a discardable one is copied, never mapped) */
	if ((prot & VM_PROT_WRITE) && (badge & MEMOBJ_RDONLY))
		return -EPERM;
	uint64_t total = m->mo_npages * PAGE_SIZE;
	if (!size || !IS_ALIGNED(off, PAGE_SIZE) || off > total || size > total - off)
		return -EINVAL;
	int maxprot = VM_PROT_READ | (badge & MEMOBJ_RDONLY ? 0 : VM_PROT_WRITE);
	int err = vm_map_obj(curproc->p_vmspace, &addr, m, off / PAGE_SIZE, size, prot, maxprot);
	return err ? err : (long)addr;
}

/*
 * (handle, offset, size, prot, addr) -> address: a private copy of the
 * object from offset (page aligned, within it), copy on write: a
 * program's or library's segment.  Past the object's end it is zeroes.
 * Any handle will do, a read-only one too; prot may be anything.  At
 * addr if not 0 (where nothing is mapped, unless VM_REPLACE: then what
 * is goes), else where the kernel likes.
 */
long sys_vm_map_copy(struct trap_frame *f)
{
	struct memobj *m = (struct memobj *)handle_get(curproc, frame_arg(f, 0), KOBJ_MEMOBJ,
						       NULL);
	uint64_t off = frame_arg(f, 1), size = frame_arg(f, 2);
	int flags = frame_arg(f, 3), prot = flags & ~VM_REPLACE;
	vaddr_t addr = frame_arg(f, 4);

	if (!m)
		return -EBADF;
	if ((prot & ~(VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE)) || m->mo_discardable ||
	    m->mo_dma || !size || !IS_ALIGNED(off, PAGE_SIZE) || off > m->mo_npages * PAGE_SIZE)
		return -EINVAL;
	int err = vm_replace(addr, size, flags);
	if (!err)
		err = vm_map_copy(curproc->p_vmspace, &addr, m, off / PAGE_SIZE, size, prot);
	return err ? err : (long)addr;
}

/*
 * (handle, first, paddr_t *out, n, device): the physical addresses of
 * pages first.. of a DMA object, for the device it was made for, whose
 * resource the caller must hold.  Returns how many were given.
 */
long sys_memobj_pages(struct trap_frame *f)
{
	struct memobj *m = (struct memobj *)handle_get(curproc, frame_arg(f, 0), KOBJ_MEMOBJ, NULL);
	size_t first = frame_arg(f, 1), n = frame_arg(f, 3);
	paddr_t *out = (paddr_t *)frame_arg(f, 2);
	uint32_t dev;

	if (!m)
		return -EBADF;
	int err = devres_pci_function(frame_arg(f, 4), &dev);
	if (err)
		return err;
	if (!m->mo_dma || dev != m->mo_dev)
		return -EPERM;
	if (first >= m->mo_npages)
		return -EINVAL;
	n = MIN(n, m->mo_npages - first);
	if (copyout(m->mo_pages + first, out, n * sizeof(paddr_t)))
		return -EFAULT;
	return n;
}

/* ------------------------------------------------------------ copying */

/*
 * Copy len bytes between the object at off and the user's buf (the
 * caller has checked the range): to the user if 'out'.  The pages must
 * all be there, else -ENOENT and nothing is copied; with 'fill', those
 * that are not are given new ones, zeroed, first.
 */
static long memobj_copy(struct memobj *m, uint64_t off, char *buf, size_t len, bool out,
			bool fill)
{
	size_t first = off / PAGE_SIZE, last = (off + len - 1) / PAGE_SIZE;
	long err = 0;

	m->mo_busy = true;                      /* (copyout may allocate, and reclaim) */
	for (size_t i = first; i <= last && !err; i++) {
		if (m->mo_pages[i])
			continue;
		if (!fill)
			err = -ENOENT;
		else if (!(m->mo_pages[i] = vm_phys_alloc_zeroed(0)))
			err = -ENOMEM;
		else
			cached_pages++;
	}
	while (len > 0 && !err) {
		size_t i = off / PAGE_SIZE, in = off % PAGE_SIZE;
		size_t n = MIN(len, PAGE_SIZE - in);
		char *page = phys_to_virt(m->mo_pages[i] & ~(paddr_t)MO_REF);
		/*
		 * A write-combining object's pages are copied through the
		 * direct map, which is cached: its lines are flushed first
		 * (the CPU may have fetched them ahead, before the object's
		 * mappings or a device last wrote them: stale, to be read,
		 * or written back over theirs) and afterwards (written to
		 * memory, where the others read).
		 */
		if (m->mo_wc)
			pmap_flush_phys(m->mo_pages[i] + in, n);
		if (out) {
			/*
			 * Marked read for the clock, a discardable one's only:
			 * the others' entries stay plain addresses, as those
			 * mapping their pages (and DMA) take them.
			 */
			if (m->mo_discardable)
				m->mo_pages[i] |= MO_REF;
			err = copyout(page + in, buf, n);
		} else {
			err = copyin(buf, page + in, n);
		}
		if (m->mo_wc)
			pmap_flush_phys(m->mo_pages[i] + in, n);
		off += n;
		buf += n;
		len -= n;
	}
	m->mo_busy = false;
	return err;
}

/* The object a handle names, and [off, off + len) checked to lie in it. */
static struct memobj *memobj_range(struct trap_frame *f, uint64_t *badge, long *err)
{
	struct memobj *m = (struct memobj *)handle_get(curproc, frame_arg(f, 0), KOBJ_MEMOBJ,
						       badge);
	uint64_t off = frame_arg(f, 1), len = frame_arg(f, 3);
	*err = -EBADF;
	if (!m)
		return NULL;
	*err = -EINVAL;
	if (!len || off > m->mo_npages * PAGE_SIZE || len > m->mo_npages * PAGE_SIZE - off)
		return NULL;
	return m;
}

/*
 * (handle, offset, buf, len): copy from the object.  -ENOENT if a page
 * of a discardable object was taken back.
 */
long sys_memobj_read(struct trap_frame *f)
{
	long err;
	struct memobj *m = memobj_range(f, NULL, &err);
	if (!m)
		return err;
	return memobj_copy(m, frame_arg(f, 1), (char *)frame_arg(f, 2), frame_arg(f, 3), true,
			   false);
}

/*
 * (handle, offset, buf, len, flags): copy into the object, with a handle
 * that may write.  -ENOENT if a page of a discardable object was taken
 * back, unless MEMOBJ_FILL, which gives back those taken, zeroed, first
 * (-ENOMEM if it cannot): for writing a whole block of the holder's.
 */
long sys_memobj_write(struct trap_frame *f)
{
	uint64_t badge;
	long err;
	struct memobj *m = memobj_range(f, &badge, &err);
	unsigned flags = frame_arg(f, 4);
	if (!m)
		return err;
	if (badge & MEMOBJ_RDONLY)
		return -EPERM;
	if (flags & ~MEMOBJ_FILL)
		return -EINVAL;
	return memobj_copy(m, frame_arg(f, 1), (char *)frame_arg(f, 2), frame_arg(f, 3), false,
			   flags & MEMOBJ_FILL);
}

/* ---------------------------------------------------------- reclaiming */

/*
 * The clock: the hand sweeps the pages of every discardable object in
 * turn; a page read since it last passed is spared (its mark cleared),
 * one not is taken.  Two sweeps at most, so that every page has been
 * passed once unmarked.  Objects being copied are passed over.
 */
size_t memobj_reclaim(size_t n)
{
	size_t freed = 0, budget = 2 * discard_pages;
	struct memobj *m = hand ? hand : LIST_FIRST(&dlist);

	KDASSERT(kernel_locked());
	while (m && freed < n && budget > 0) {
		if (m->mo_busy) {
			budget -= MIN(budget, m->mo_npages - m->mo_hand);
			m->mo_hand = m->mo_npages;
		}
		for (; m->mo_hand < m->mo_npages && freed < n && budget > 0; m->mo_hand++, budget--) {
			paddr_t *pp = &m->mo_pages[m->mo_hand];
			if (*pp & MO_REF) {
				*pp &= ~(paddr_t)MO_REF;
			} else if (*pp) {
				vm_phys_free(*pp, 0);
				*pp = 0;
				cached_pages--;
				freed++;
			}
		}
		if (m->mo_hand >= m->mo_npages) {
			m->mo_hand = 0;
			m = LIST_NEXT(m, mo_dlink) ? LIST_NEXT(m, mo_dlink) : LIST_FIRST(&dlist);
		}
	}
	hand = m;
	return freed;
}

size_t memobj_cached(void)
{
	return cached_pages;
}
