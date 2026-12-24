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

void memobj_free(struct kobj *o)
{
	struct memobj *m = (struct memobj *)o;
	for (size_t i = 0; i < m->mo_npages; i++)
		if (m->mo_pages[i])
			vm_phys_free(m->mo_pages[i], 0);
	if (m->mo_domain) {
		domain_uncharge_mem(m->mo_domain, m->mo_npages * PAGE_SIZE);
		domain_put(m->mo_domain);
	}
	kmem_free(m->mo_pages, m->mo_npages * sizeof(paddr_t));
	kmem_free(m, sizeof(*m));
}

/* A new object, charged to our domain (and keeping it) as long as it is. */
static struct memobj *memobj_alloc(size_t size)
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
	for (size_t i = 0; i < m->mo_npages; i++) {
		if (!(m->mo_pages[i] = vm_phys_alloc_zeroed(0))) {
			memobj_free(&m->mo_kobj);
			return NULL;
		}
	}
	return m;
}

/* (size) -> handle to a new object of that many bytes (rounded up to pages). */
long sys_memobj_create(struct trap_frame *f)
{
	size_t size = frame_arg(f, 0);
	if (size == 0 || size > MEMOBJ_MAX)
		return -EINVAL;
	struct memobj *m = memobj_alloc(ALIGN_UP(size, PAGE_SIZE));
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
	if (size > MEMOBJ_MAX)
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
	if (frame_arg(f, 3) & ~(VM_PROT_READ | VM_PROT_WRITE))
		return -EINVAL;
	if ((prot & VM_PROT_WRITE) && (badge & MEMOBJ_RDONLY))
		return -EPERM;
	uint64_t total = m->mo_npages * PAGE_SIZE;
	if (!size || !IS_ALIGNED(off, PAGE_SIZE) || off > total || size > total - off)
		return -EINVAL;
	int maxprot = VM_PROT_READ | (badge & MEMOBJ_RDONLY ? 0 : VM_PROT_WRITE);
	int err = vm_map_obj(curproc->p_vmspace, &addr, m, off / PAGE_SIZE, size, prot, maxprot);
	return err ? err : (long)addr;
}
