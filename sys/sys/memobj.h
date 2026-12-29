/*
 * Memory objects: memory that processes share.
 *
 * A memory object is a kernel object holding pages of memory, zeroed
 * when it is made (memobj_create).  Each process holding a handle to it
 * may map it (vm_map_obj), all of it or a part, as often as it likes;
 * every mapping sees the same pages, so what one process writes the
 * others see at once.  Handles pass by IPC like any other, which is how
 * an object is shared.  The pages are freed when the last handle is
 * closed and the last mapping removed (vm_free), in either order.
 *
 * An object may grow (memobj_resize), never shrink: what is mapped stays.
 *
 * A handle whose badge has MEMOBJ_RDONLY set maps only read-only.  A
 * handle's badge, once set, cannot be changed (handle_dup keeps it), so
 * a holder of the object makes a read-only handle with
 * handle_dup(h, MEMOBJ_RDONLY) and may pass that on: whoever receives it,
 * and whoever they pass it to, can read the object and never write it.
 *
 * A mapping counts in the memory of each process that maps it (as ps
 * shows it), the pages once for each mapping.
 *
 * Discardable objects (MEMOBJ_DISCARDABLE) hold caches: memory the
 * kernel may take back when it runs out, rather than fail.  One starts
 * with no pages, and is never mapped; its holder copies in and out of
 * it (memobj_write, memobj_read), each call a page's worth or more,
 * and the kernel takes back pages not used lately (by the clock
 * algorithm: a page read since the hand last passed is spared once).
 * A page taken back is gone: reading it, or writing part of it, fails
 * with ENOENT, and the holder must fetch the data again from wherever
 * it came from and write it whole (MEMOBJ_FILL, which gives the pages
 * back, zeroed, first).  The copy is done
 * under the kernel lock, the object marked busy, so a page is never
 * taken back while copied.
 *
 * DMA objects (MEMOBJ_DMA, made with a PCI function's device resource)
 * are ordinary ones whose pages that function may also reach, as it
 * does vm_alloc_dma memory: a GPU's buffers, which programs map and the
 * device reads.  Their pages are not contiguous; the driver, holding
 * the function's resource, gets their physical addresses with
 * memobj_pages to tell the device.  When the object goes, its pages are
 * taken from the device before they are freed.  The driver must keep a
 * handle for as long as the device may use them.  They do not grow.
 * With MEMOBJ_WC too, every mapping of them is write-combining, and
 * their pages are in no CPU cache when made (nor after memobj_read and
 * memobj_write): for a device that reads them without looking in the
 * CPUs' caches, as a display does its framebuffers.
 */
#ifndef _SYS_MEMOBJ_H_
#define _SYS_MEMOBJ_H_

#include <stdint.h>

#define MEMOBJ_RDONLY   0x1             /* in a handle's badge */
#define MEMOBJ_MAX      (256ul << 20)   /* the largest object, in bytes */
#define MEMOBJ_DISCARD_MAX (2ul << 30)  /* ... the largest discardable one */

/* memobj_create flags. */
#define MEMOBJ_DISCARDABLE 0x1          /* a cache the kernel may take pages of */
#define MEMOBJ_DMA      0x2             /* a PCI function reaches its pages too */
#define MEMOBJ_WC       0x4             /* (with MEMOBJ_DMA) mapped write-combining */

/* memobj_write flags. */
#define MEMOBJ_FILL     0x1             /* give back pages taken back, zeroed, first */

#ifdef _KERNEL
#include <sys/kobj.h>
#include <sys/queue.h>
#include <sys/types.h>

struct domain;

struct memobj {
	struct kobj mo_kobj;    /* must be first */
	size_t mo_npages;
	paddr_t *mo_pages;              /* (discardable: 0 if not there, MO_REF if read) */
	struct domain *mo_domain;       /* where it was made: charged for it */
	bool mo_discardable;
	bool mo_dma;                    /* mapped for device mo_dev (MEMOBJ_DMA) */
	bool mo_wc;                     /* mapped write-combining (MEMOBJ_WC) */
	bool mo_busy;                   /* being copied: no page is taken back */
	uint32_t mo_dev;
	size_t mo_hand;                 /* where the clock stopped in it */
	LIST_ENTRY(memobj) mo_dlink;    /* on the list of discardable objects */
};

#define MO_REF 0x1                      /* in mo_pages: read since the hand passed */

void memobj_free(struct kobj *o);

/*
 * Out of memory: take back pages of discardable objects, wanting n.
 * Returns how many were freed (0: none left to take).
 */
size_t memobj_reclaim(size_t n);

/* Pages that discardable objects hold now. */
size_t memobj_cached(void);
#endif

#endif
