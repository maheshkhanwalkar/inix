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
 */
#ifndef _SYS_MEMOBJ_H_
#define _SYS_MEMOBJ_H_

#include <stdint.h>

#define MEMOBJ_RDONLY   0x1             /* in a handle's badge */
#define MEMOBJ_MAX      (256ul << 20)   /* the largest object, in bytes */

#ifdef _KERNEL
#include <sys/kobj.h>
#include <sys/types.h>

struct domain;

struct memobj {
	struct kobj mo_kobj;    /* must be first */
	size_t mo_npages;
	paddr_t *mo_pages;
	struct domain *mo_domain;       /* where it was made: charged for it */
};

void memobj_free(struct kobj *o);
#endif

#endif
