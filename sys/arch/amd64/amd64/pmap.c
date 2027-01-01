/*
 * amd64 page table management.
 *
 * Page tables are reached through the direct map, so no recursive mapping
 * tricks are needed.  The upper (kernel) half of every PML4 points at the
 * same 256 PDPT pages, which are allocated once in pmap_bootstrap(); later
 * kernel mappings therefore show up in all address spaces automatically.
 * The kernel's pages are global (PG_G): a switch of address spaces keeps
 * them in the TLB, and invlpg takes them out of it whatever the PCID.
 *
 * PCID (when the CPU has it) tags the TLB's entries with an address
 * space's id, so that a switch keeps the rest of them too.  Each CPU
 * gives out its own ids, 1 to 4095 (the kernel's is 0), one to each
 * address space the first time it runs there; the space keeps it while
 * the CPU's generation lasts.  Out of ids, the CPU flushes its whole TLB
 * and starts a new generation.  So an id is never given out again
 * while entries tagged with it may be in the TLB, and an address space
 * can be let go without a flush.  When a space's mappings change, the
 * CPUs running it are shot down as without PCID (pmap_update), and the
 * others forget its id: they give it a fresh one the next time it runs
 * there, and what they have tagged with the old one is never used.
 */
#include <sys/boot.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/machdep.h>
#include <sys/spinlock.h>
#include <sys/systm.h>
#include <vm/pmap.h>
#include <vm/vm.h>
#include <vm/vm_phys.h>
#include <machine/cpufunc.h>
#include <lib/libkern/libkern.h>

#define NPTE      512
#define KERNEL_PML4_FIRST 256      /* first PML4 slot of the kernel half */
#define NBPD      (2ul << 20)      /* bytes mapped by a 2 MiB page */

static struct pmap kernel_pmap;
static spinlock_t kernel_pmap_lock = SPINLOCK_INIT;

struct pmap *pmap_kernel(void)
{
	return &kernel_pmap;
}

static inline uint64_t *table(paddr_t pa)
{
	return phys_to_virt(pa & PG_FRAME);
}

static inline unsigned pte_index(vaddr_t va, int level)
{
	return (va >> (PAGE_SHIFT + 9 * level)) & (NPTE - 1);
}

/*
 * Find the level-0 entry for va, creating intermediate tables if 'create'.
 * Intermediate entries are fully permissive; the leaf decides.
 */
static uint64_t *pte_lookup(struct pmap *pm, vaddr_t va, bool create)
{
	uint64_t *t = table(pm->pm_root);

	for (int level = 3; level > 0; level--) {
		uint64_t *e = &t[pte_index(va, level)];
		if (!(*e & PG_V)) {
			if (!create)
				return NULL;
			paddr_t pa = vm_phys_alloc_zeroed(0);
			if (!pa)
				return NULL;
			*e = pa | PG_V | PG_RW | PG_U;
		}
		if (*e & PG_PS)
			return NULL;        /* inside a large page */
		t = table(*e);
	}
	return &t[pte_index(va, 0)];
}

static uint64_t make_pte(struct pmap *pm, paddr_t pa, int prot, int flags)
{
	uint64_t pte = pa;

	if (flags & PMAP_WRITE_COMBINE)
		pte |= PG_WT;               /* PAT entry 1 = WC (see machdep.c) */
	else if (flags & PMAP_NOCACHE)
		pte |= PG_WT | PG_N;        /* PAT entry 3 = UC */
	if (!(prot & (VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE)))
		return pte | PG_HELD;       /* no access: kept, not present */
	pte |= PG_V;
	if (prot & VM_PROT_WRITE)
		pte |= PG_RW;
	if (!(prot & VM_PROT_EXECUTE))
		pte |= PG_NX;
	pte |= pm == &kernel_pmap ? PG_G : PG_U;
	return pte;
}

int pmap_enter(struct pmap *pm, vaddr_t va, paddr_t pa, int prot, int flags)
{
	bool kernel = pm == &kernel_pmap;
	if (kernel)
		spin_lock(&kernel_pmap_lock);
	uint64_t *pte = pte_lookup(pm, va, true);
	if (pte)
		*pte = make_pte(pm, pa, prot, flags);
	if (kernel)
		spin_unlock(&kernel_pmap_lock);
	return pte ? 0 : -ENOMEM;
}

paddr_t pmap_remove(struct pmap *pm, vaddr_t va)
{
	uint64_t *pte = pte_lookup(pm, va, false);
	if (!pte || !(*pte & (PG_V | PG_HELD)))
		return 0;
	paddr_t pa = *pte & PG_FRAME;
	*pte = 0;
	invlpg(va);
	return pa;
}

bool pmap_protect(struct pmap *pm, vaddr_t va, int prot)
{
	uint64_t *pte = pte_lookup(pm, va, false);
	if (!pte || !(*pte & (PG_V | PG_HELD)))
		return false;
	int flags = (*pte & PG_N) ? PMAP_NOCACHE : (*pte & PG_WT) ? PMAP_WRITE_COMBINE : 0;
	*pte = make_pte(pm, *pte & PG_FRAME, prot, flags);
	invlpg(va);
	return true;
}

vaddr_t pmap_next(struct pmap *pm, vaddr_t va, vaddr_t end)
{
	uint64_t *t = table(pm->pm_root);
	vaddr_t next = va + PAGE_SIZE;

	for (int level = 3; level > 0; level--) {
		uint64_t e = t[pte_index(va, level)];
		if (!(e & PG_V)) {
			/* No table below: skip all it would have mapped. */
			vaddr_t span = (vaddr_t)PAGE_SIZE << (9 * level);
			next = ALIGN_DOWN(va, span) + span;
			break;
		}
		if (e & PG_PS)
			break;
		t = table(e);
	}
	return next > va && next < end ? next : end;
}

bool pmap_extract(struct pmap *pm, vaddr_t va, paddr_t *pa, int *prot)
{
	uint64_t *pte = pte_lookup(pm, va, false);
	if (!pte || !(*pte & PG_V))
		return false;
	if (pa)
		*pa = (*pte & PG_FRAME) | (va & (PAGE_SIZE - 1));
	if (prot)
		*prot = VM_PROT_READ | ((*pte & PG_RW) ? VM_PROT_WRITE : 0) |
			((*pte & PG_NX) ? 0 : VM_PROT_EXECUTE);
	return true;
}

int pmap_cache(struct pmap *pm, vaddr_t va)
{
	uint64_t *pte = pte_lookup(pm, va, false);
	if (!pte || !(*pte & PG_V))
		return 0;
	return (*pte & PG_N) ? PMAP_NOCACHE : (*pte & PG_WT) ? PMAP_WRITE_COMBINE : 0;
}

struct pmap *pmap_create(void)
{
	paddr_t root = vm_phys_alloc_zeroed(0);
	if (!root)
		return NULL;
	struct pmap *pm = kmem_zalloc(sizeof(*pm));
	if (!pm) {
		vm_phys_free(root, 0);
		return NULL;
	}
	pm->pm_root = root;
	/* Share the kernel half. */
	memcpy(table(root) + KERNEL_PML4_FIRST, table(kernel_pmap.pm_root) + KERNEL_PML4_FIRST,
	       (NPTE - KERNEL_PML4_FIRST) * sizeof(uint64_t));
	return pm;
}

/* Free the page table pages of the user half (levels 3..1). */
static void free_tables(paddr_t pa, int level)
{
	if (level > 0) {
		uint64_t *t = table(pa);
		int n = level == 3 ? KERNEL_PML4_FIRST : NPTE;
		for (int i = 0; i < n; i++)
			if ((t[i] & PG_V) && !(t[i] & PG_PS))
				free_tables(t[i] & PG_FRAME, level - 1);
	}
	vm_phys_free(pa & PG_FRAME, 0);
}

void pmap_destroy(struct pmap *pm)
{
	KASSERT(pm != &kernel_pmap);
	KASSERT((read_cr3() & PG_FRAME) != pm->pm_root);
	free_tables(pm->pm_root, 3);
	kmem_free(pm, sizeof(*pm));
}

/* The pmap loaded on each CPU, to maintain pm_active. */
static struct pmap *cur_pmap[MAX_CPUS];

#define MAX_PCID        4095
#define CR3_NOFLUSH     (1ul << 63)     /* (with PCID) keep the id's entries */

/* With PCID: each CPU's generation (0 until its first) and the next id it gives out. */
static struct {
	uint32_t gen;
	uint16_t next;
} pcids[MAX_CPUS];

/* The CR3 for pm on CPU id: with its PCID, taking a new one if it has none here. */
static uint64_t pcid_cr3(struct pmap *pm, unsigned id)
{
	if (pm == &kernel_pmap)
		return pm->pm_root | CR3_NOFLUSH;               /* (id 0: global pages only) */
	if (pcids[id].gen && __atomic_load_n(&pm->pm_pcid[id].gen, __ATOMIC_SEQ_CST) == pcids[id].gen)
		return pm->pm_root | pm->pm_pcid[id].pcid | CR3_NOFLUSH;
	if (!pcids[id].gen || pcids[id].next > MAX_PCID) {
		/* A new generation: no entry of the old one's ids may be left. */
		uint64_t cr4 = read_cr4();
		write_cr4(cr4 & ~CR4_PGE);              /* (flushes all, every id) */
		write_cr4(cr4);
		pcids[id].gen++;
		pcids[id].next = 1;
	}
	pm->pm_pcid[id].pcid = pcids[id].next++;
	__atomic_store_n(&pm->pm_pcid[id].gen, pcids[id].gen, __ATOMIC_SEQ_CST);
	return pm->pm_root | pm->pm_pcid[id].pcid;      /* (a fresh id: flush it anyway) */
}

void pmap_activate(struct pmap *pm)
{
	unsigned id = this_cpu()->id;
	struct pmap *old = cur_pmap[id];

	if (old == pm)
		return;
	if (old)
		__atomic_and_fetch(&old->pm_active[id / 64], ~(1ul << (id % 64)), __ATOMIC_SEQ_CST);
	/*
	 * Active first, then the id: pmap_update forgets ids first, then
	 * looks at who is active, so either we see the id forgotten or it
	 * sees us and shoots us down.
	 */
	__atomic_or_fetch(&pm->pm_active[id / 64], 1ul << (id % 64), __ATOMIC_SEQ_CST);
	cur_pmap[id] = pm;
	write_cr3(cpu_features.pcid ? pcid_cr3(pm, id) : pm->pm_root);
}

/*
 * TLB shootdown.  The requester holds the kernel lock, so there is only
 * ever one request in flight.  Targets answer from the IPI handler, or
 * from the kernel lock spin loop if they are waiting for the lock with
 * interrupts disabled.
 */
static volatile uint64_t tlb_pending[PMAP_CPU_WORDS];
static volatile paddr_t tlb_root;

void pmap_update(struct pmap *pm)
{
	unsigned self = this_cpu()->id;
	bool any = false;

	KDASSERT(kernel_locked());
	/* With PCID: the CPUs not running it forget its id (and we do, if not). */
	if (cpu_features.pcid && pm != &kernel_pmap)
		for (unsigned i = 0; i < cpu_count; i++)
			if (i != self || cur_pmap[self] != pm)
				__atomic_store_n(&pm->pm_pcid[i].gen, 0, __ATOMIC_SEQ_CST);
	tlb_root = pm->pm_root;
	for (int w = 0; w < PMAP_CPU_WORDS; w++) {
		uint64_t mask = pm->pm_active[w];
		if (w == (int)(self / 64))
			mask &= ~(1ul << (self % 64));
		__atomic_store_n(&tlb_pending[w], mask, __ATOMIC_SEQ_CST);
		any |= mask != 0;
	}
	if (!any)
		return;
	for (unsigned i = 0; i < cpu_count; i++)
		if (tlb_pending[i / 64] & (1ul << (i % 64)))
			cpu_send_tlb_shootdown(&cpus[i]);
	for (int w = 0; w < PMAP_CPU_WORDS; w++)
		while (__atomic_load_n(&tlb_pending[w], __ATOMIC_ACQUIRE))
			cpu_relax();
}

/* (clflush's line is 64 bytes on every amd64 CPU: CPUID 1's EBX 15:8.) */
void pmap_flush_phys(paddr_t pa, size_t len)
{
	uintptr_t va = (uintptr_t)phys_to_virt(pa), end = va + len;
	__asm__ volatile("mfence" ::: "memory");
	for (va &= ~(uintptr_t)63; va < end; va += 64)
		__asm__ volatile("clflush (%0)" : : "r"(va) : "memory");
	__asm__ volatile("mfence" ::: "memory");
}

void pmap_tlb_poll(void)
{
	unsigned id = this_cpu()->id;
	uint64_t bit = 1ul << (id % 64);

	if (!(__atomic_load_n(&tlb_pending[id / 64], __ATOMIC_ACQUIRE) & bit))
		return;
	uint64_t cr3 = read_cr3();
	if ((cr3 & PG_FRAME) == tlb_root)
		write_cr3(cr3);             /* flush its non-global entries (its PCID's) */
	__atomic_and_fetch(&tlb_pending[id / 64], ~bit, __ATOMIC_SEQ_CST);
}

void pmap_invalidate_page(vaddr_t va)
{
	invlpg(va);
}

/* ------------------------------------------------------------ bootstrap */

static void enter_large(vaddr_t va, paddr_t pa)
{
	uint64_t *t = table(kernel_pmap.pm_root);
	for (int level = 3; level > 1; level--) {
		uint64_t *e = &t[pte_index(va, level)];
		if (!(*e & PG_V))
			*e = vm_phys_alloc_zeroed(0) | PG_V | PG_RW;
		t = table(*e);
	}
	t[pte_index(va, 1)] = pa | PG_V | PG_RW | PG_PS | PG_G | PG_NX;
}

static void map_kernel_range(char *start, char *end, int prot)
{
	for (vaddr_t va = (vaddr_t)start; va < (vaddr_t)end; va += PAGE_SIZE)
		if (pmap_enter(&kernel_pmap, va, virt_to_phys((void *)va), prot, 0))
			panic("pmap: out of memory mapping the kernel");
}

static bool is_ram(uint32_t type)
{
	return type != BOOT_MEM_RESERVED;
}

void pmap_bootstrap(void)
{
	kernel_pmap.pm_root = vm_phys_alloc_zeroed(0);
	if (!kernel_pmap.pm_root)
		panic("pmap: no memory for the kernel page tables");

	/* Pre-allocate the kernel half's PDPTs so every pmap can share them. */
	uint64_t *pml4 = table(kernel_pmap.pm_root);
	for (int i = KERNEL_PML4_FIRST; i < NPTE; i++)
		pml4[i] = vm_phys_alloc_zeroed(0) | PG_V | PG_RW;

	/* Direct map of all RAM (including ACPI tables) with 2 MiB pages. */
	for (uint32_t i = 0; i < boot_info.mem_count; i++) {
		const struct boot_mem_range *r = &boot_mem[i];
		if (!is_ram(r->type))
			continue;
		for (paddr_t pa = ALIGN_DOWN(r->base, NBPD); pa < r->base + r->size; pa += NBPD)
			enter_large(HHDM_BASE + pa, pa);
	}

	/* The kernel image, with per-section permissions. */
	map_kernel_range(__kernel_start, __text_end, VM_PROT_READ | VM_PROT_EXECUTE);
	map_kernel_range(__text_end, __rodata_end, VM_PROT_READ);
	map_kernel_range(__rodata_end, __kernel_end, VM_PROT_READ | VM_PROT_WRITE);

	write_cr3(kernel_pmap.pm_root);
	if (cpu_features.pcid)
		printf("pmap: PCID: address space switches keep the TLB\n");
}
