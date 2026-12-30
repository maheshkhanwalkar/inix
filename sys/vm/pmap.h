/*
 * pmap: the machine dependent page table layer (as in BSD).
 *
 * The machine independent VM code describes mappings page by page; each
 * port translates them into its MMU's format in sys/arch/<m>/<m>/pmap.c.
 * Mappings in the kernel pmap are shared by every address space.
 */
#ifndef _VM_PMAP_H_
#define _VM_PMAP_H_

#include <sys/types.h>
#include <machine/pmap.h>

/* Protection bits. */
#define VM_PROT_READ    0x1
#define VM_PROT_WRITE   0x2
#define VM_PROT_EXECUTE 0x4
/* With vm_alloc's and vm_map_copy's protection: replace what is mapped there (<sys/syscall.h>). */
#define VM_REPLACE      0x100

/* pmap_enter flags: cache attributes (default: write-back). */
#define PMAP_NOCACHE       0x1      /* uncached, for device registers */
#define PMAP_WRITE_COMBINE 0x2      /* write-combining, for framebuffers */

/* Switch from the loader's page tables to the kernel pmap. */
void pmap_bootstrap(void);
struct pmap *pmap_kernel(void);

struct pmap *pmap_create(void);
void pmap_destroy(struct pmap *pm);    /* all user pages must be removed */

/*
 * Map one page.  Pages in a non-kernel pmap are user accessible.  With
 * no protection bits the page is mapped but not accessible: it is still
 * removed (and its address returned) by pmap_remove, but neither
 * pmap_extract nor the MMU finds it.  Returns 0 or -ENOMEM if a page
 * table could not be allocated.
 */
int pmap_enter(struct pmap *pm, vaddr_t va, paddr_t pa, int prot, int flags);

/*
 * Write [pa, pa + len) back from the data caches and drop it from them:
 * for memory a device reads (or a write-combining mapping reaches)
 * without looking in the caches, written through the direct map.
 */
void pmap_flush_phys(paddr_t pa, size_t len);

/*
 * Unmap one page; returns its physical address, or 0 if none was mapped.
 * Only this CPU's TLB is updated: call pmap_update() after a batch of
 * removals and before reusing the freed pages.
 */
paddr_t pmap_remove(struct pmap *pm, vaddr_t va);

/*
 * Change the protection of a mapped page (this CPU's TLB only, as above).
 * Returns whether one was mapped.
 */
bool pmap_protect(struct pmap *pm, vaddr_t va, int prot);

/*
 * The next address after va, at most end, that may have a page mapped:
 * va + PAGE_SIZE, or further if va's page tables are not there.  For
 * walking sparse regions (demand-zero memory) without visiting each page.
 */
vaddr_t pmap_next(struct pmap *pm, vaddr_t va, vaddr_t end);

/* Flush stale translations of pm from all other CPUs (TLB shootdown). */
void pmap_update(struct pmap *pm);

/* Look up a mapping; fills in *pa and *prot (either may be NULL). */
bool pmap_extract(struct pmap *pm, vaddr_t va, paddr_t *pa, int *prot);

/* How a mapped page is cached: 0 (as the direct map), PMAP_NOCACHE or PMAP_WRITE_COMBINE. */
int pmap_cache(struct pmap *pm, vaddr_t va);

/* Load this pmap on the current CPU. */
void pmap_activate(struct pmap *pm);

/* Invalidate the current CPU's TLB entry for va. */
void pmap_invalidate_page(vaddr_t va);

#endif
