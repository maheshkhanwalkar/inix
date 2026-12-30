/*
 * arm64 page table management: 4 KiB pages, 4 levels, 48-bit addresses.
 *
 * The kernel half has its own tables (TTBR1), the same for every
 * address space; a process's are only its user half (TTBR0).  Page
 * tables are reached through the direct map.
 *
 * User mappings are not global: the TLB tags them with the address
 * space id (ASID) in TTBR0, so a switch of address spaces keeps what
 * the TLB holds of each (see "Address space ids" below).  The TLB
 * instructions broadcast to every CPU (the inner shareable domain), so
 * a page unmapped is gone from all of them when pmap_remove returns:
 * pmap_update has nothing left to do.
 *
 * A valid entry is never changed into another valid one for a different
 * page or memory type without being made invalid (and flushed) first
 * ("break before make"); permissions may change in place.
 */
#include <sys/boot.h>
#include <sys/cpu.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/machdep.h>
#include <sys/spinlock.h>
#include <sys/systm.h>
#include <vm/pmap.h>
#include <vm/vm.h>
#include <vm/vm_phys.h>
#include <machine/armreg.h>
#include <machine/cpufunc.h>
#include <lib/libkern/libkern.h>

#define NPTE      512
#define NBPD      (2ul << 20)      /* bytes mapped by a level 2 block */

static struct pmap kernel_pmap;
static spinlock_t kernel_pmap_lock = SPINLOCK_INIT;
static paddr_t empty_root;              /* TTBR0 of kernel threads: nothing mapped */
static bool icache_sync_needed, dcache_clean_needed;
static unsigned dcache_line;

/*
 * Address space ids.  pm_asid holds a generation in its upper bits and
 * the id, 8 or 16 bits (ID_AA64MMFR0_EL1.ASIDBits), in the lower.  Ids
 * are handed out in order as address spaces are loaded; when none is
 * left, a new generation begins: the TLBs of every CPU are flushed and
 * each address space gets a new id when next loaded.  Those loaded on
 * some CPU at that moment keep theirs into the new generation, since
 * their CPUs go on using them.  Id 0 is the kernel's, for its empty
 * user half.  Everything here is under the kernel lock.
 */
#define ASID_MASK       UL(0xffff)
#define ASID_GEN        (ASID_MASK + 1)         /* one generation */
#define TTBR_ASID_SHIFT 48

static unsigned asid_limit = 1u << 8;           /* ids: 1 .. asid_limit - 1 */
static uint64_t asid_gen = ASID_GEN;            /* the current generation */
static unsigned asid_next = 1;
static uint64_t asid_used[(ASID_MASK + 1) / 64];  /* this generation's ids */
static struct pmap *cur_pmap[MAX_CPUS];         /* each CPU's address space */

/* A new generation keeps an id for each CPU, and must have one left over. */
_Static_assert(MAX_CPUS < (1 << 8) - 1, "more CPUs than 8-bit address space ids");

struct pmap *pmap_kernel(void)
{
	return &kernel_pmap;
}

static inline uint64_t *table(paddr_t pa)
{
	return phys_to_virt(pa & PTE_ADDR);
}

static inline unsigned pte_index(vaddr_t va, int level)
{
	return (va >> (PAGE_SHIFT + 9 * level)) & (NPTE - 1);
}

/* (Tables and their entries are written as normal memory, which the walks see.) */
static inline void tlb_flush_page(struct pmap *pm, vaddr_t va)
{
	uint64_t arg = (va >> PAGE_SHIFT) & 0xfffffffffful;
	dsb_ishst();
	if (pm == &kernel_pmap)
		__asm__ volatile("tlbi vaale1is, %0" : : "r"(arg) : "memory");
	else
		__asm__ volatile("tlbi vale1is, %0"
				 : : "r"(arg | (pm->pm_asid & ASID_MASK) << TTBR_ASID_SHIFT)
				 : "memory");
	dsb_ish();
	isb();
}

/*
 * Find the level-3 entry for va, creating intermediate tables if
 * 'create'.  Intermediate entries allow everything; the leaf decides.
 */
static uint64_t *pte_lookup(struct pmap *pm, vaddr_t va, bool create)
{
	uint64_t *t = table(pm->pm_root);

	for (int level = 3; level > 0; level--) {
		uint64_t *e = &t[pte_index(va, level)];
		if (!(*e & PTE_VALID)) {
			if (!create)
				return NULL;
			paddr_t pa = vm_phys_alloc_zeroed(0);
			if (!pa)
				return NULL;
			dsb_ishst();            /* (the table's zeros before the entry) */
			*e = pa | PTE_VALID | PTE_TABLE;
		}
		if (!(*e & PTE_TABLE))
			return NULL;        /* inside a block */
		t = table(*e);
	}
	return &t[pte_index(va, 0)];
}

static uint64_t make_pte(struct pmap *pm, paddr_t pa, int prot, int flags)
{
	uint64_t pte = pa | PTE_TABLE | PTE_AF | PTE_PXN | PTE_UXN;

	if (flags & PMAP_NOCACHE)
		pte |= PTE_ATTR(ATTR_DEVICE);
	else
		pte |= PTE_SH_IS | PTE_ATTR(flags & PMAP_WRITE_COMBINE ? ATTR_NORMAL_NC : ATTR_NORMAL);
	if (pm != &kernel_pmap)
		pte |= PTE_NG | PTE_AP_USER;
	if (!(prot & VM_PROT_WRITE))
		pte |= PTE_AP_RO;
	if ((prot & VM_PROT_EXECUTE) && !(flags & PMAP_NOCACHE))
		pte &= pm == &kernel_pmap ? ~PTE_PXN : ~PTE_UXN;
	if (!(prot & (VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE)))
		return (pte & ~PTE_TABLE) | PTE_HELD;  /* no access: kept, not valid */
	return pte | PTE_VALID;
}

static int pte_flags(uint64_t pte)
{
	switch ((pte >> 2) & 7) {
	case ATTR_DEVICE:    return PMAP_NOCACHE;
	case ATTR_NORMAL_NC: return PMAP_WRITE_COMBINE;
	default:             return 0;
	}
}

/*
 * Code written to a page through the direct map must reach the
 * instruction caches before the page is executed: cleaned from the data
 * caches to where both meet, and the instruction caches emptied (unless
 * the CPU says they need neither, CTR_EL0.IDC and DIC).
 */
static void sync_icache(paddr_t pa)
{
	if (dcache_clean_needed) {
		uintptr_t va = (uintptr_t)phys_to_virt(pa);
		for (uintptr_t p = va; p < va + PAGE_SIZE; p += dcache_line)
			__asm__ volatile("dc cvau, %0" : : "r"(p) : "memory");
		dsb_ish();
	}
	if (icache_sync_needed) {
		__asm__ volatile("ic ialluis" ::: "memory");
		dsb_ish();
		isb();
	}
}

/* Store a new entry where *pte was. */
static void set_pte(struct pmap *pm, vaddr_t va, uint64_t *pte, uint64_t new)
{
	uint64_t old = *pte;
	if ((old & PTE_VALID) && ((old ^ new) & (PTE_ADDR | PTE_ATTR(7) | PTE_VALID))) {
		*pte = 0;                       /* break before make */
		tlb_flush_page(pm, va);
	}
	if ((new & PTE_VALID) && !(new & PTE_UXN) && pm != &kernel_pmap)
		sync_icache(new & PTE_ADDR);
	*pte = new;
	if (old & PTE_VALID)
		tlb_flush_page(pm, va);
	else
		dsb_ishst();                    /* (seen by walks from now on) */
}

int pmap_enter(struct pmap *pm, vaddr_t va, paddr_t pa, int prot, int flags)
{
	bool kernel = pm == &kernel_pmap;
	if (kernel)
		spin_lock(&kernel_pmap_lock);
	uint64_t *pte = pte_lookup(pm, va, true);
	if (pte)
		set_pte(pm, va, pte, make_pte(pm, pa, prot, flags));
	if (kernel)
		spin_unlock(&kernel_pmap_lock);
	return pte ? 0 : -ENOMEM;
}

paddr_t pmap_remove(struct pmap *pm, vaddr_t va)
{
	uint64_t *pte = pte_lookup(pm, va, false);
	if (!pte || !(*pte & (PTE_VALID | PTE_HELD)))
		return 0;
	paddr_t pa = *pte & PTE_ADDR;
	bool valid = *pte & PTE_VALID;
	*pte = 0;
	if (valid)
		tlb_flush_page(pm, va);
	return pa;
}

bool pmap_protect(struct pmap *pm, vaddr_t va, int prot)
{
	uint64_t *pte = pte_lookup(pm, va, false);
	if (!pte || !(*pte & (PTE_VALID | PTE_HELD)))
		return false;
	set_pte(pm, va, pte, make_pte(pm, *pte & PTE_ADDR, prot, pte_flags(*pte)));
	return true;
}

vaddr_t pmap_next(struct pmap *pm, vaddr_t va, vaddr_t end)
{
	uint64_t *t = table(pm->pm_root);
	vaddr_t next = va + PAGE_SIZE;

	for (int level = 3; level > 0; level--) {
		uint64_t e = t[pte_index(va, level)];
		if (!(e & PTE_VALID)) {
			/* No table below: skip all it would have mapped. */
			vaddr_t span = (vaddr_t)PAGE_SIZE << (9 * level);
			next = ALIGN_DOWN(va, span) + span;
			break;
		}
		if (!(e & PTE_TABLE))
			break;
		t = table(e);
	}
	return next > va && next < end ? next : end;
}

bool pmap_extract(struct pmap *pm, vaddr_t va, paddr_t *pa, int *prot)
{
	uint64_t *pte = pte_lookup(pm, va, false);
	if (!pte || !(*pte & PTE_VALID))
		return false;
	if (pa)
		*pa = (*pte & PTE_ADDR) | (va & (PAGE_SIZE - 1));
	if (prot) {
		uint64_t xn = pm == &kernel_pmap ? PTE_PXN : PTE_UXN;
		*prot = VM_PROT_READ | ((*pte & PTE_AP_RO) ? 0 : VM_PROT_WRITE) |
			((*pte & xn) ? 0 : VM_PROT_EXECUTE);
	}
	return true;
}

int pmap_cache(struct pmap *pm, vaddr_t va)
{
	uint64_t *pte = pte_lookup(pm, va, false);
	return pte && (*pte & PTE_VALID) ? pte_flags(*pte) : 0;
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
	return pm;
}

/* Free a user pmap's tables (levels 3..1 below the root). */
static void free_tables(paddr_t pa, int level)
{
	if (level > 0) {
		uint64_t *t = table(pa);
		for (int i = 0; i < NPTE; i++)
			if ((t[i] & PTE_VALID) && (t[i] & PTE_TABLE))
				free_tables(t[i] & PTE_ADDR, level - 1);
	}
	vm_phys_free(pa & PTE_ADDR, 0);
}

/*
 * Its id is not taken back: nothing has it again before the next
 * generation, whose flush takes what the TLBs still hold under it.
 */
void pmap_destroy(struct pmap *pm)
{
	KASSERT(pm != &kernel_pmap);
	for (unsigned i = 0; i < cpu_count; i++)
		KASSERT(cur_pmap[i] != pm);
	free_tables(pm->pm_root, 3);
	kmem_free(pm, sizeof(*pm));
}

static void asid_take(unsigned id)
{
	asid_used[id / 64] |= UL(1) << (id % 64);
}

/* A new generation: see "Address space ids" at the top. */
static void asid_rollover(void)
{
	asid_gen += ASID_GEN;
	asid_next = 1;
	memset(asid_used, 0, sizeof(asid_used));
	asid_take(0);
	for (unsigned i = 0; i < cpu_count; i++) {
		struct pmap *pm = cur_pmap[i];
		if (pm && pm != &kernel_pmap) {
			pm->pm_asid = asid_gen | (pm->pm_asid & ASID_MASK);
			asid_take(pm->pm_asid & ASID_MASK);
		}
	}
	__asm__ volatile("dsb ishst; tlbi vmalle1is; dsb ish; isb" ::: "memory");
}

static uint64_t asid_alloc(void)
{
	for (;;) {
		for (; asid_next < asid_limit; asid_next++) {
			if (!(asid_used[asid_next / 64] & (UL(1) << (asid_next % 64)))) {
				asid_take(asid_next);
				return asid_gen | asid_next++;
			}
		}
		asid_rollover();
	}
}

/* Load pm's user half on this CPU (the kernel's: nothing there). */
void pmap_activate(struct pmap *pm)
{
	unsigned cpu = this_cpu()->id;
	paddr_t root = empty_root;
	uint64_t asid = 0;

	if (cur_pmap[cpu] == pm)
		return;
	if (pm != &kernel_pmap) {
		KDASSERT(kernel_locked());
		if ((pm->pm_asid & ~ASID_MASK) != asid_gen)
			pm->pm_asid = asid_alloc();     /* (none yet, or an old generation's) */
		root = pm->pm_root;
		asid = pm->pm_asid & ASID_MASK;
	}
	cur_pmap[cpu] = pm;
	dsb_ishst();
	WRITE_SPECIALREG(ttbr0_el1, root | asid << TTBR_ASID_SHIFT);
	isb();
}

/*
 * A CPU just started: off the identity map it started on, and its TLB
 * flushed of that map's global block, which no id would keep apart from
 * user addresses.
 */
void pmap_init_cpu(void)
{
	cur_pmap[this_cpu()->id] = &kernel_pmap;
	dsb_ishst();
	WRITE_SPECIALREG(ttbr0_el1, empty_root);
	isb();
	__asm__ volatile("tlbi vmalle1; dsb nsh; isb" ::: "memory");
}

/* Cleaned and invalidated to the point of coherency, where devices read. */
void pmap_flush_phys(paddr_t pa, size_t len)
{
	uintptr_t va = (uintptr_t)phys_to_virt(pa), end = va + len;
	dsb_ish();
	for (va &= ~(uintptr_t)(dcache_line - 1); va < end; va += dcache_line)
		__asm__ volatile("dc civac, %0" : : "r"(va) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}

/* The TLB instructions have done it all (see the top). */
void pmap_update(struct pmap *pm)
{
	dsb_ish();
}

void pmap_tlb_poll(void)
{
}

/* (A user address: under every id.) */
void pmap_invalidate_page(vaddr_t va)
{
	if (va >= USER_TOP) {
		tlb_flush_page(&kernel_pmap, va);
		return;
	}
	dsb_ishst();
	__asm__ volatile("tlbi vaae1is, %0" : : "r"((va >> PAGE_SHIFT) & 0xfffffffffful)
			 : "memory");
	dsb_ish();
	isb();
}

/* ------------------------------------------------------------ bootstrap */

static void enter_block(vaddr_t va, paddr_t pa)
{
	uint64_t *t = table(kernel_pmap.pm_root);
	for (int level = 3; level > 1; level--) {
		uint64_t *e = &t[pte_index(va, level)];
		if (!(*e & PTE_VALID))
			*e = vm_phys_alloc_zeroed(0) | PTE_VALID | PTE_TABLE;
		t = table(*e);
	}
	t[pte_index(va, 1)] = pa | PTE_VALID | PTE_AF | PTE_SH_IS | PTE_ATTR(ATTR_NORMAL) |
			      PTE_PXN | PTE_UXN;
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
	uint64_t ctr = READ_SPECIALREG(ctr_el0);
	dcache_line = 4u << ((ctr >> 16) & 0xf);
	dcache_clean_needed = !(ctr & (1ul << 28));     /* IDC */
	icache_sync_needed = !(ctr & (1ul << 29));      /* DIC */

	kernel_pmap.pm_root = vm_phys_alloc_zeroed(0);
	empty_root = vm_phys_alloc_zeroed(0);
	if (!kernel_pmap.pm_root || !empty_root)
		panic("pmap: no memory for the kernel page tables");

	/*
	 * Direct map of all RAM (including ACPI tables) with 2 MiB blocks,
	 * rounded out to them: no device registers lie so close to RAM on
	 * the machines this is for (the loader maps it the same way).
	 */
	for (uint32_t i = 0; i < boot_info.mem_count; i++) {
		const struct boot_mem_range *r = &boot_mem[i];
		if (!is_ram(r->type))
			continue;
		for (paddr_t pa = ALIGN_DOWN(r->base, NBPD); pa < r->base + r->size; pa += NBPD)
			enter_block(HHDM_BASE + pa, pa);
	}

	/* The kernel image, with per-section permissions. */
	map_kernel_range(__kernel_start, __text_end, VM_PROT_READ | VM_PROT_EXECUTE);
	map_kernel_range(__text_end, __rodata_end, VM_PROT_READ);
	map_kernel_range(__rodata_end, __kernel_end, VM_PROT_READ | VM_PROT_WRITE);

	/* The serial console, where the loader had it (see pl011.c). */
	if (boot_info.serial.base)
		pmap_enter(&kernel_pmap, HHDM_BASE + ALIGN_DOWN(boot_info.serial.base, PAGE_SIZE),
			   ALIGN_DOWN(boot_info.serial.base, PAGE_SIZE),
			   VM_PROT_READ | VM_PROT_WRITE, PMAP_NOCACHE);

	/* 16-bit ids if the CPUs have them (the others copy our TCR). */
	if (((READ_SPECIALREG(id_aa64mmfr0_el1) >> 4) & 0xf) == 2) {
		WRITE_SPECIALREG(tcr_el1, READ_SPECIALREG(tcr_el1) | TCR_AS);
		asid_limit = ASID_MASK + 1;
	}
	asid_take(0);

	dsb_ishst();
	WRITE_SPECIALREG(ttbr1_el1, kernel_pmap.pm_root);
	WRITE_SPECIALREG(ttbr0_el1, empty_root);
	cur_pmap[0] = &kernel_pmap;
	isb();
	__asm__ volatile("tlbi vmalle1is; dsb ish; isb" ::: "memory");
}

/* The kernel's tables (for starting other CPUs). */
paddr_t pmap_kernel_root(void)
{
	return kernel_pmap.pm_root;
}
