/*
 * kmem: small object allocator.
 *
 * Requests up to KMEM_MAX_SMALL bytes are rounded up to a power of two
 * and served from per-size free lists, refilled one page at a time.
 * Larger requests go straight to the buddy allocator.  Small-object pages
 * are never returned to the page allocator; that keeps this allocator
 * trivial and is fine for a kernel whose object counts are bounded.
 */
#include <sys/kmem.h>
#include <sys/spinlock.h>
#include <sys/systm.h>
#include <vm/vm.h>
#include <vm/vm_phys.h>
#include <lib/libkern/libkern.h>

#define KMEM_MIN_SHIFT 4                    /* 16 bytes */
#define KMEM_MAX_SHIFT 11                   /* 2 KiB */
#define KMEM_MAX_SMALL (1u << KMEM_MAX_SHIFT)
#define KMEM_CLASSES   (KMEM_MAX_SHIFT - KMEM_MIN_SHIFT + 1)

struct kmem_free {
	struct kmem_free *next;
};

static struct kmem_free *free_list[KMEM_CLASSES];
static spinlock_t kmem_lock = SPINLOCK_INIT;

static unsigned size_class(size_t size)
{
	unsigned shift = KMEM_MIN_SHIFT;
	while ((1ul << shift) < size)
		shift++;
	return shift - KMEM_MIN_SHIFT;
}

/* Carve a fresh page into objects of the given class. */
static bool refill(unsigned cls)
{
	paddr_t pa = vm_phys_alloc(0);
	if (!pa)
		return false;
	size_t objsize = 1ul << (cls + KMEM_MIN_SHIFT);
	char *page = phys_to_virt(pa);
	for (size_t off = 0; off < PAGE_SIZE; off += objsize) {
		struct kmem_free *f = (struct kmem_free *)(page + off);
		f->next = free_list[cls];
		free_list[cls] = f;
	}
	return true;
}

void *kmem_alloc(size_t size)
{
	if (size == 0)
		size = 1;
	if (size > KMEM_MAX_SMALL) {
		paddr_t pa = vm_phys_alloc(vm_phys_order(size));
		return pa ? phys_to_virt(pa) : NULL;
	}

	unsigned cls = size_class(size);
	spin_lock(&kmem_lock);
	if (!free_list[cls] && !refill(cls)) {
		spin_unlock(&kmem_lock);
		return NULL;
	}
	struct kmem_free *f = free_list[cls];
	free_list[cls] = f->next;
	spin_unlock(&kmem_lock);
	return f;
}

void *kmem_zalloc(size_t size)
{
	void *p = kmem_alloc(size);
	if (p)
		memset(p, 0, size);
	return p;
}

void kmem_free(void *ptr, size_t size)
{
	if (!ptr)
		return;
	if (size == 0)
		size = 1;
	if (size > KMEM_MAX_SMALL) {
		vm_phys_free(virt_to_phys(ptr), vm_phys_order(size));
		return;
	}
	unsigned cls = size_class(size);
	struct kmem_free *f = ptr;
	spin_lock(&kmem_lock);
	f->next = free_list[cls];
	free_list[cls] = f;
	spin_unlock(&kmem_lock);
}
