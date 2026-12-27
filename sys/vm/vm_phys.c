/*
 * Buddy allocator for physical pages.
 *
 * Free blocks of each order are kept on doubly linked lists threaded
 * through the free pages themselves (via the direct map), so the only
 * bookkeeping overhead is one byte per page:
 *
 *   meta[pfn] = FREE_HEAD | order   if pfn heads a free block
 *             = 0                      otherwise
 *
 * Freeing a block looks at its buddy (pfn ^ (1 << order)); if the buddy
 * heads a free block of the same order the two merge, repeatedly.
 */
#include <sys/boot.h>
#include <sys/memobj.h>
#include <sys/spinlock.h>
#include <sys/systm.h>
#include <vm/vm.h>
#include <vm/vm_phys.h>
#include <lib/libkern/libkern.h>

#define FREE_HEAD 0x80

struct free_block {
	struct free_block *next, *prev;
};

static struct free_block *free_lists[VM_PHYS_MAX_ORDER + 1];
static uint8_t *meta;
static uint16_t *shares;                /* per page: spaces mapping it but one (fork) */
static size_t max_pfn;
static size_t total_pages, free_pages;
static spinlock_t vm_phys_lock = SPINLOCK_INIT;

/* Physical memory below 1 MiB is left to firmware and the SMP trampoline. */
#define LOW_MEMORY_END (1ul << 20)

static inline size_t pfn_of(paddr_t pa) { return pa >> PAGE_SHIFT; }
static inline struct free_block *block_of(size_t pfn)
{
	return phys_to_virt((paddr_t)pfn << PAGE_SHIFT);
}

static void list_push(unsigned order, size_t pfn)
{
	struct free_block *b = block_of(pfn);
	b->prev = NULL;
	b->next = free_lists[order];
	if (b->next)
		b->next->prev = b;
	free_lists[order] = b;
	meta[pfn] = FREE_HEAD | order;
}

static void list_remove(unsigned order, size_t pfn)
{
	struct free_block *b = block_of(pfn);
	if (b->prev)
		b->prev->next = b->next;
	else
		free_lists[order] = b->next;
	if (b->next)
		b->next->prev = b->prev;
	meta[pfn] = 0;
}

static void free_block(size_t pfn, unsigned order)
{
	free_pages += 1ul << order;
	while (order < VM_PHYS_MAX_ORDER) {
		size_t buddy = pfn ^ (1ul << order);
		if (buddy >= max_pfn || meta[buddy] != (FREE_HEAD | order))
			break;
		list_remove(order, buddy);
		pfn &= ~(1ul << order);   /* the merged block starts at the lower one */
		order++;
	}
	list_push(order, pfn);
}

/* Free an arbitrary page range by splitting it into maximal aligned blocks. */
static void free_range(paddr_t start, paddr_t end)
{
	size_t pfn = pfn_of(ALIGN_UP(start, PAGE_SIZE));
	size_t last = pfn_of(ALIGN_DOWN(end, PAGE_SIZE));

	if (pfn < pfn_of(LOW_MEMORY_END))
		pfn = pfn_of(LOW_MEMORY_END);
	while (pfn < last) {
		unsigned order = 0;
		while (order < VM_PHYS_MAX_ORDER && !(pfn & ((2ul << order) - 1)) &&
		       pfn + (2ul << order) <= last)
			order++;
		free_block(pfn, order);
		pfn += 1ul << order;
	}
}

static bool counts_as_ram(uint32_t type)
{
	return type == BOOT_MEM_USABLE || type == BOOT_MEM_RECLAIMABLE;
}

void vm_phys_init(void)
{
	/* Size the metadata array from the highest allocatable address. */
	for (uint32_t i = 0; i < boot_info.mem_count; i++) {
		const struct boot_mem_range *r = &boot_mem[i];
		if (counts_as_ram(r->type) && pfn_of(r->base + r->size) > max_pfn)
			max_pfn = pfn_of(r->base + r->size);
	}

	/*
	 * Carve the arrays (meta's byte and shares' count per page) out of the
	 * first usable range above 1 MiB that fits.
	 */
	size_t meta_size = ALIGN_UP(max_pfn * (sizeof(*meta) + sizeof(*shares)) + sizeof(*shares),
				    PAGE_SIZE);
	paddr_t meta_pa = 0;
	for (uint32_t i = 0; i < boot_info.mem_count && !meta_pa; i++) {
		const struct boot_mem_range *r = &boot_mem[i];
		paddr_t start = MAX(r->base, LOW_MEMORY_END);
		if (r->type == BOOT_MEM_USABLE && start + meta_size <= r->base + r->size)
			meta_pa = start;
	}
	if (!meta_pa)
		panic("vm_phys: no room for page metadata");
	meta = phys_to_virt(meta_pa);
	memset(meta, 0, meta_size);
	shares = (uint16_t *)ALIGN_UP((uintptr_t)(meta + max_pfn), sizeof(*shares));

	for (uint32_t i = 0; i < boot_info.mem_count; i++) {
		const struct boot_mem_range *r = &boot_mem[i];
		if (counts_as_ram(r->type))
			total_pages += r->size / PAGE_SIZE;
		if (r->type != BOOT_MEM_USABLE)
			continue;
		paddr_t start = r->base, end = r->base + r->size;
		/* Skip the metadata array itself. */
		if (meta_pa >= start && meta_pa < end) {
			free_range(start, meta_pa);
			start = meta_pa + meta_size;
		}
		free_range(start, end);
	}
	printf("vm_phys: %zu MiB RAM, %zu MiB free\n", total_pages >> 8, free_pages >> 8);
}

bool vm_phys_is_ram(paddr_t pa, size_t size)
{
	for (uint32_t i = 0; i < boot_info.mem_count; i++) {
		const struct boot_mem_range *r = &boot_mem[i];
		if (counts_as_ram(r->type) && pa < r->base + r->size && r->base < pa + size)
			return true;
	}
	return false;
}

/*
 * Release the loader's memory once the kernel runs on its own page
 * tables, keeping the kernel image, initrd and bootinfo.
 */
void vm_phys_reclaim_boot_memory(void)
{
	struct { paddr_t start, end; } keep[] = {
		{ boot_info.kernel_phys, boot_info.kernel_phys + boot_info.kernel_size },
		{ boot_info.initrd_phys, boot_info.initrd_phys + ALIGN_UP(boot_info.initrd_size, PAGE_SIZE) },
		{ boot_info.bootinfo_phys, boot_info.bootinfo_phys + boot_info.bootinfo_size },
	};
	size_t before = free_pages;

	spin_lock(&vm_phys_lock);
	for (uint32_t i = 0; i < boot_info.mem_count; i++) {
		const struct boot_mem_range *r = &boot_mem[i];
		if (r->type != BOOT_MEM_RECLAIMABLE)
			continue;
		/* Free the parts of the range not covered by any kept region. */
		paddr_t pos = r->base, end = r->base + r->size;
		while (pos < end) {
			paddr_t stop = end;
			bool kept = false;
			for (size_t k = 0; k < ARRAY_SIZE(keep); k++) {
				if (keep[k].start <= pos && pos < keep[k].end) {
					pos = keep[k].end;
					kept = true;
					break;
				}
				if (keep[k].start > pos && keep[k].start < stop)
					stop = keep[k].start;
			}
			if (!kept) {
				free_range(pos, stop);
				pos = stop;
			}
		}
	}
	spin_unlock(&vm_phys_lock);
	printf("vm_phys: reclaimed %zu KiB of loader memory\n", (free_pages - before) * 4);
}

static paddr_t alloc_block(unsigned order)
{
	unsigned o;

	spin_lock(&vm_phys_lock);
	for (o = order; o <= VM_PHYS_MAX_ORDER && !free_lists[o]; o++)
		;
	if (o > VM_PHYS_MAX_ORDER) {
		spin_unlock(&vm_phys_lock);
		return 0;
	}
	size_t pfn = virt_to_phys(free_lists[o]) >> PAGE_SHIFT;
	list_remove(o, pfn);
	/* Split: hand the upper halves back until the block is the right size. */
	while (o > order) {
		o--;
		list_push(o, pfn + (1ul << o));
	}
	free_pages -= 1ul << order;
	spin_unlock(&vm_phys_lock);
	return (paddr_t)pfn << PAGE_SHIFT;
}

/*
 * Out of memory, take back pages of discardable memory objects (caches:
 * <sys/memobj.h>) and try again, while there are any.  Only with the
 * kernel lock, which covers the objects (not early in boot, or on the
 * way in, before the lock is taken).  For a block of more than a page
 * this may free much of the caches, as the pages freed must merge into
 * one block: rare (DMA memory), and better than failing.
 */
paddr_t vm_phys_alloc(unsigned order)
{
	paddr_t pa = alloc_block(order);
	while (!pa && kernel_locked() && memobj_reclaim(MAX(1ul << order, 32)))
		pa = alloc_block(order);
	return pa;
}

paddr_t vm_phys_alloc_zeroed(unsigned order)
{
	paddr_t pa = vm_phys_alloc(order);
	if (pa)
		memset(phys_to_virt(pa), 0, PAGE_SIZE << order);
	return pa;
}

void vm_phys_free(paddr_t pa, unsigned order)
{
	KDASSERT(IS_ALIGNED(pa, PAGE_SIZE << order));
	spin_lock(&vm_phys_lock);
	KDASSERT(!(meta[pfn_of(pa)] & FREE_HEAD));
	free_block(pfn_of(pa), order);
	spin_unlock(&vm_phys_lock);
}

/*
 * (The counts change under the kernel lock, as address spaces do; a
 * page shared is never freed by anything else.)
 */
bool vm_page_share(paddr_t pa)
{
	size_t pfn = pfn_of(pa);
	KDASSERT(pfn < max_pfn);
	if (shares[pfn] == UINT16_MAX)
		return false;
	shares[pfn]++;
	return true;
}

bool vm_page_shared(paddr_t pa)
{
	size_t pfn = pfn_of(pa);
	return pfn < max_pfn && shares[pfn];
}

void vm_page_release(paddr_t pa)
{
	size_t pfn = pfn_of(pa);
	if (pfn < max_pfn && shares[pfn])
		shares[pfn]--;
	else
		vm_phys_free(pa, 0);
}

unsigned vm_phys_order(size_t bytes)
{
	unsigned order = 0;
	while ((PAGE_SIZE << order) < bytes)
		order++;
	return order;
}


void vm_phys_stats(struct vm_phys_stats *st)
{
	st->total_pages = total_pages;
	st->free_pages = free_pages;
}
