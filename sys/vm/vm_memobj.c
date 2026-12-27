/* Memory objects (see <sys/memobj.h>) and their system calls. */
#include <sys/errno.h>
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
	for (size_t i = 0; i < m->mo_npages; i++)
		if (m->mo_pages[i])
			vm_phys_free(m->mo_pages[i] & ~(paddr_t)MO_REF, 0);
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
 * (size, flags) -> handle to a new object of that many bytes (rounded
 * up to pages); flags: MEMOBJ_DISCARDABLE.
 */
long sys_memobj_create(struct trap_frame *f)
{
	size_t size = frame_arg(f, 0);
	unsigned flags = frame_arg(f, 1);
	bool discardable = flags & MEMOBJ_DISCARDABLE;
	if (size == 0 || size > (discardable ? MEMOBJ_DISCARD_MAX : MEMOBJ_MAX) ||
	    (flags & ~MEMOBJ_DISCARDABLE))
		return -EINVAL;
	struct memobj *m = memobj_alloc(ALIGN_UP(size, PAGE_SIZE), discardable);
	if (!m)
		return -ENOMEM;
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
	if (size > MEMOBJ_MAX || m->mo_discardable)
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
		if (out) {
			m->mo_pages[i] |= MO_REF;
			err = copyout(page + in, buf, n);
		} else {
			err = copyin(buf, page + in, n);
		}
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
