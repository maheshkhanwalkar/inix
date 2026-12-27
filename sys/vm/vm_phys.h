/*
 * Physical memory allocator: a binary buddy allocator handing out blocks
 * of 2^order contiguous pages.
 */
#ifndef _VM_VM_PHYS_H_
#define _VM_VM_PHYS_H_

#include <sys/types.h>

#define VM_PHYS_MAX_ORDER 10            /* largest block: 4 MiB */

void vm_phys_init(void);
void vm_phys_reclaim_boot_memory(void);

/* Return 0 when out of memory. */
paddr_t vm_phys_alloc(unsigned order);
paddr_t vm_phys_alloc_zeroed(unsigned order);
void vm_phys_free(paddr_t pa, unsigned order);

/* Does [pa, pa + size) overlap RAM (the allocator's, or the loader's)? */
bool vm_phys_is_ram(paddr_t pa, size_t size);

/*
 * Anonymous pages shared copy-on-write between address spaces (fork):
 * each page counts the spaces mapping it besides its first.  A page
 * allocated is its one space's alone.
 *
 * vm_page_share: one more space maps pa; false if it cannot be counted
 * (too many), in which case the page must be copied instead.
 * vm_page_shared: does another space map pa too?
 * vm_page_release: a space lets go of pa, which is freed with its last.
 */
bool vm_page_share(paddr_t pa);
bool vm_page_shared(paddr_t pa);
void vm_page_release(paddr_t pa);

/* Smallest order whose block holds 'bytes'. */
unsigned vm_phys_order(size_t bytes);

struct vm_phys_stats {
	size_t total_pages;
	size_t free_pages;
};
void vm_phys_stats(struct vm_phys_stats *st);

#endif
