/*
 * User address spaces.
 *
 * An address space is a pmap plus a sorted list of regions.  Anonymous
 * memory is demand-zero: a page is allocated, zeroed, the first time it
 * is touched, by the page fault handler when the process touches it
 * (vm_fault), or by vm_copy() when the kernel does.  The kernel itself
 * never takes page faults on user memory: it reaches it only through
 * vm_copy(), which walks the page tables and fills in what is missing.
 * DMA, device memory and memory objects are mapped whole, at once.
 *
 * Memory is charged (to RLIMIT_AS and the process domain's limit) when
 * it is mapped, all of it, as before: limits are on what a process may
 * come to use, and mmap is where it learns it may not.  The machine's
 * memory is not reserved, though: a page that cannot be had when it is
 * first touched is a SIGBUS for the process (or ENOMEM for the call).
 *
 * Anonymous memory may start as a memory object's contents rather than
 * zeroes (vm_map_copy): a private copy of the object, copy on write.
 * Its pages are the object's own, read-only, until written, when the
 * writer gets a copy of the page; so processes mapping the same program
 * or library share every page none of them writes.  A page present in
 * such a region is the object's if it is the object's page at that
 * offset, the region's own if not.  Pages past the object's end are
 * zeroes.  Only memory that may be written is charged to the domain:
 * read-only copies (programs' text) are the object's pages, or, once
 * made writable (vm_protect), charged then.
 *
 * A region's protection may change (vm_protect), within the most it was
 * given (r_maxprot: a read-only object stays read-only); a region with
 * none keeps its pages, unreachable.  Changing or unmapping part of a
 * region splits it.
 */
#ifndef _VM_VM_MAP_H_
#define _VM_VM_MAP_H_

#include <sys/queue.h>
#include <sys/types.h>

struct domain;

enum vm_region_type {
	VMR_ANON,               /* zeroed pages owned by the region */
	VMR_PHYS,               /* device memory, not owned */
	VMR_DMA,                /* physically contiguous, owned */
	VMR_SHARED,             /* pages of a memory object, which it holds */
};

struct memobj;

struct vm_region {
	TAILQ_ENTRY(vm_region) r_link;
	vaddr_t r_start, r_end;
	int r_prot;
	int r_maxprot;           /* what vm_protect may give it */
	enum vm_region_type r_type;
	paddr_t r_phys;          /* VMR_DMA: first page; VMR_PHYS: base */
	unsigned r_order;        /* VMR_DMA: buddy order */
	struct memobj *r_obj;    /* VMR_SHARED, and VMR_ANON copied: the object (a reference) */
	size_t r_objpage;        /* VMR_SHARED, VMR_ANON copied: the object's page at r_start */
	bool r_charged;          /* VMR_ANON: charged to the domain (writable once) */
	uint32_t r_dev;          /* VMR_DMA: the device it is for (<sys/iommu.h>) */
};

struct vmspace {
	struct pmap *vs_pmap;
	TAILQ_HEAD(, vm_region) vs_regions;
	size_t vs_size;          /* bytes of memory owned by this space */
	size_t vs_resident;      /* ... of it in memory now (anon pages touched, DMA, objects) */
	size_t vs_maxsize;       /* ... at most (RLIMIT_AS) */
	struct domain *vs_domain;  /* its process's, which its memory is charged to */
	int vs_refs;             /* processes using it (more than one: vfork) */
};

struct vmspace *vmspace_create(void);          /* with one reference */
void vmspace_release(struct vmspace *vs);      /* the last frees memory, then the pmap */

/*
 * Give child (new, empty) a copy of parent (fork): anonymous memory is
 * shared copy-on-write, each page read-only in both until one writes it
 * and gets a copy of its own; memory objects stay shared; device and
 * DMA memory is the parent's alone.  The child is charged for all of
 * it, as for memory it mapped.  On failure (-ENOMEM) the child holds
 * part of it, which vmspace_release frees.
 */
int vmspace_fork(struct vmspace *child, struct vmspace *parent);

/* Is va in anonymous memory (for futexes: such a word is the space's own)? */
bool vm_is_anon(struct vmspace *vs, vaddr_t va);

/*
 * Create regions.  *addr is the requested address, or 0 to let the kernel
 * choose; on success it holds the chosen address.  Returns 0 or -errno.
 */
int vm_map_anon(struct vmspace *vs, vaddr_t *addr, size_t size, int prot);
int vm_map_phys(struct vmspace *vs, vaddr_t *addr, paddr_t pa, size_t size,
		int prot, int cache);
/*
 * DMA memory for device dev (<sys/iommu.h>): physically contiguous, and
 * mapped for the device in its IOMMU, if one confines it.
 */
int vm_map_dma(struct vmspace *vs, vaddr_t *addr, size_t size, uint32_t dev, paddr_t *pa);
/*
 * Pages [first, first + size / PAGE_SIZE) of a memory object (checked by
 * the caller), never to be more accessible than maxprot.
 */
int vm_map_obj(struct vmspace *vs, vaddr_t *addr, struct memobj *m, size_t first,
	       size_t size, int prot, int maxprot);
/*
 * Anonymous memory whose pages start as the object's from page first
 * (zeroes past its end), copied when written.  The caller checks first
 * is within the object, and that no discardable or DMA object is given.
 */
int vm_map_copy(struct vmspace *vs, vaddr_t *addr, struct memobj *m, size_t first,
		size_t size, int prot);
/*
 * Is [va, va + len) of vs all in one read-only copy never made writable
 * (so all of it is the object's: a program the caller mapped to spawn)?
 * Then the object and its page at va's: true.  (No reference is taken.)
 */
bool vm_copy_source(struct vmspace *vs, vaddr_t va, size_t len, struct memobj **m,
		    size_t *page);

/*
 * Unmap whatever is mapped in [addr, addr + size) (nothing is fine).  DMA
 * memory goes only as a whole region.  Returns 0 or -errno.
 */
int vm_unmap(struct vmspace *vs, vaddr_t addr, size_t size);
/* For a system call mapping at addr: unmap there first if flags has VM_REPLACE (vm_syscalls.c). */
int vm_replace(vaddr_t addr, size_t size, int flags);

/*
 * Change the protection of [addr, addr + size), which must be mapped
 * throughout (-ENOMEM), within each region's r_maxprot (-EACCES).
 */
int vm_protect(struct vmspace *vs, vaddr_t addr, size_t size, int prot);

/*
 * Make the mapping at [addr, addr + oldsize), one region's, newsize
 * long, as mremap with MREMAP_MAYMOVE: shorter, by unmapping its end;
 * longer, if it is a memory object's (a memfd made longer), by mapping
 * the object again from the same page, where there is room, and
 * unmapping the old.  Nothing else grows (-ENOMEM: the caller copies,
 * as it would on Linux with no room).  *out: where it is now.
 */
int vm_remap(struct vmspace *vs, vaddr_t addr, size_t oldsize, size_t newsize, vaddr_t *out);

/* Free [addr, addr + size)'s anonymous pages, to be zero again (MADV_DONTNEED); 0 or -errno. */
int vm_discard(struct vmspace *vs, vaddr_t addr, size_t size);

/*
 * The page at va is not present: if it is anonymous memory not touched
 * yet, and the region allows 'access' (VM_PROT_*), give it a zeroed page
 * (or the object's page, or a copy of it to write, for a copy).
 * Returns 0 (or the page was there already), -EFAULT (nothing is mapped
 * there), -EACCES (not for that access), or -ENOMEM.
 */
int vm_fault(struct vmspace *vs, vaddr_t va, int access);

/*
 * Copy between address spaces (NULL means kernel memory).  Fails with
 * -EFAULT unless every page is mapped (and writable at the destination),
 * or -ENOMEM if a page touched for the first time cannot be had.
 */
int vm_copy(struct vmspace *dst, vaddr_t dva, struct vmspace *src, vaddr_t sva, size_t len);
/*
 * Copy from another space without changing it, for a core dump: pages
 * never touched are zeroes, as they would be (they are not made), and
 * device memory is not read (-EACCES).
 */
int vm_copy_core(struct vmspace *dst, vaddr_t dva, struct vmspace *src, vaddr_t sva,
		 size_t len);
/* The same as vm_copy, but may write to read-only memory (loading programs). */
int vm_copy_init(struct vmspace *dst, vaddr_t dva, struct vmspace *src, vaddr_t sva,
		 size_t len);

/* Copy from/to the current process; the usual BSD names. */
int copyin(const void *uaddr, void *kaddr, size_t len);
int copyout(const void *kaddr, void *uaddr, size_t len);
/* Copy a NUL terminated string of at most len - 1 characters. */
int copyinstr(const void *uaddr, char *kaddr, size_t len);

#endif
