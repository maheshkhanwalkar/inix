/*
 * Kernel virtual area (KVA_BASE..KVA_BASE+KVA_SIZE).
 *
 * Device mappings are allocated with a simple bump pointer and never
 * freed: drivers map their registers once.  An unmapped guard page is
 * left between allocations so overruns fault instead of corrupting.
 */
#include <sys/spinlock.h>
#include <sys/systm.h>
#include <vm/pmap.h>
#include <vm/vm.h>
#include <vm/vm_kern.h>

static vaddr_t kva_next = KVA_BASE;
static spinlock_t kva_lock = SPINLOCK_INIT;

static vaddr_t kva_reserve(size_t size)
{
	spin_lock(&kva_lock);
	vaddr_t va = kva_next;
	kva_next += size + PAGE_SIZE;
	spin_unlock(&kva_lock);
	if (kva_next > KVA_BASE + KVA_SIZE)
		panic("vm_kern: kernel virtual area exhausted");
	return va;
}

void *vm_map_device(paddr_t pa, size_t size, int flags)
{
	size_t off = pa & (PAGE_SIZE - 1);
	pa -= off;
	size = ALIGN_UP(size + off, PAGE_SIZE);

	vaddr_t va = kva_reserve(size);
	for (size_t i = 0; i < size; i += PAGE_SIZE)
		if (pmap_enter(pmap_kernel(), va + i, pa + i,
			       VM_PROT_READ | VM_PROT_WRITE, flags))
			panic("vm_kern: out of memory for page tables");
	return (void *)(va + off);
}
