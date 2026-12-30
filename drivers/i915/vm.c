/*
 * i915's address spaces for the GPU's engines: a client's own (a
 * PPGTT), as Gen 8 and later have them (Linux's gt/gen8_ppgtt.c, MIT):
 * 48 bits, four levels of page tables as the CPU's, each a page of 512
 * entries.  A context's register state holds its top table's address
 * (the PML4's), as the device reaches memory (through the IOMMU).
 *
 * The client says where each buffer goes (softpin: iris has its own
 * allocator of addresses), and we put it there when a batch names it
 * (vm_bind); it stays until the client closes its handle (vm_close), or
 * the address space goes.  A buffer closed while a batch still uses it
 * (a client that ends, its last batch running) stays until that batch
 * is done (vm_retired), as Linux's: else the batch would read the
 * scratch page instead (its shaders, its state), and hang the engine.  Nothing else is checked: a buffer put over
 * another hides it, in the client's own space, and the entries only
 * ever point at pages of buffers bound (held) or at the scratch page.
 *
 * Every entry of every table that maps nothing points at a table of
 * the scratch level below it, and down to the scratch page, as Linux
 * has it: a read or write of a stray address lands there instead of
 * faulting (which hangs a Gen 9 engine).  The scratch page and its
 * tables are shared by all.
 *
 * A buffer's entries are write-back (PPAT index 0: in the LLC), but a
 * framebuffer's, which are uncached (gem.c).  Entries are cached, and
 * are written back from the CPU's caches when written, as Linux does.
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <inix/drmsrv.h>
#include <inix/sys.h>
#include "i915.h"

#define PAGE            4096
#define ENTRIES         512
#define PTE_PRESENT     (1ull << 0)
#define PTE_RW          (1ull << 1)     /* (PWT, PCD, PAT 0: PPAT entry 0, write-back) */
#define PTE_UC          (3ull << 3)     /* PWT, PCD: PPAT entry 3, uncached (a framebuffer's) */
#define LEVELS          4               /* PT, PD, PDP, PML4 */
#define ADDR_BITS       48
#define CACHE_LINE      64

/* A table: a page the device reaches, and the tables below it (levels 1-3). */
struct pt {
	uint64_t *va;
	uint64_t dma;
	struct pt **child;
};

/* A buffer bound in an address space. */
struct vma {
	struct vm *vm;
	struct drm_bo *bo;                      /* (NULL: closed, still mapped) */
	uint64_t addr, size;
	uint32_t seqno;                         /* (closed: unmapped once it is done) */
	struct vma *bo_next;                    /* (the buffer's: struct gem's vmas; closed: closing) */
	struct vma *next, **prev;               /* (the address space's) */
};

struct vm {
	unsigned refs;
	void *owner;
	struct pt *pml4;
	struct vma *vmas;
};

/* ------------------------------------------------- the tables' pages */

#define CHUNK_PAGES     32

static struct page_free {
	uint64_t *va;
	uint64_t dma;
} *free_pages;
static size_t nfree, free_max, npages;   /* (free_max: room for all of them) */

static void flush(const void *p, size_t len)
{
	const char *c = (const char *)((uintptr_t)p & ~(uintptr_t)(CACHE_LINE - 1));
	for (; c < (const char *)p + len; c += CACHE_LINE)
		__builtin_ia32_clflush(c);
	__builtin_ia32_mfence();
}

/* More pages, a DMA memory object of them, mapped (kept for good, its handle too). */
static int pages_more(void)
{
	if (npages + CHUNK_PAGES > free_max) {
		size_t max = free_max ? free_max * 2 : 4 * CHUNK_PAGES;
		struct page_free *p = realloc(free_pages, max * sizeof(*p));
		if (!p)
			return -ENOMEM;
		free_pages = p;
		free_max = max;
	}
	uint64_t dma[CHUNK_PAGES];
	long h = sys_memobj_create_dma(CHUNK_PAGES * PAGE, i915_dma_res);
	if (h < 0)
		return h;
	long va = sys_vm_map_obj(h, 0, CHUNK_PAGES * PAGE, PROT_READ | PROT_WRITE);
	if (va < 0 || sys_memobj_pages(h, 0, dma, CHUNK_PAGES, i915_dma_res) != CHUNK_PAGES) {
		if (va >= 0)
			sys_vm_free((void *)va, CHUNK_PAGES * PAGE);
		sys_handle_close(h);
		return -ENOMEM;
	}
	npages += CHUNK_PAGES;
	for (unsigned i = 0; i < CHUNK_PAGES; i++)
		free_pages[nfree++] = (struct page_free){
			(uint64_t *)(va + (long)i * PAGE), dma[i] };
	return 0;
}

/* A table of level, its entries all fill. */
static struct pt *pt_new(int level, uint64_t fill)
{
	struct pt *t = calloc(1, sizeof(*t));
	if (!t || (nfree == 0 && pages_more() < 0) ||
	    (level > 0 && !(t->child = calloc(ENTRIES, sizeof(*t->child))))) {
		if (t)
			free(t);
		return NULL;
	}
	struct page_free p = free_pages[--nfree];
	t->va = p.va;
	t->dma = p.dma;
	for (unsigned i = 0; i < ENTRIES; i++)
		t->va[i] = fill;
	flush(t->va, PAGE);
	return t;
}

static void pt_free(struct pt *t, int level)
{
	for (unsigned i = 0; level > 0 && i < ENTRIES; i++)
		if (t->child[i])
			pt_free(t->child[i], level - 1);
	free_pages[nfree++] = (struct page_free){ t->va, t->dma };     /* (room: it came from there) */
	free(t->child);
	free(t);
}

/* What an empty entry of each level holds: the scratch table below (level 0: page). */
static uint64_t scratch[LEVELS];

static int scratch_init(void)
{
	if (scratch[0])
		return 0;
	if (nfree == 0 && pages_more() < 0)
		return -ENOMEM;
	struct page_free page = free_pages[--nfree];
	memset(page.va, 0, PAGE);
	flush(page.va, PAGE);
	scratch[0] = page.dma | PTE_PRESENT | PTE_RW;
	for (int level = 1; level < LEVELS; level++) {
		struct pt *t = pt_new(0, scratch[level - 1]);   /* (no children: none are made) */
		if (!t)
			return -ENOMEM;
		scratch[level] = t->dma | PTE_PRESENT | PTE_RW;
		free(t);                                /* (its page is kept) */
	}
	return 0;
}

static unsigned index_of(uint64_t addr, int level)
{
	return (addr >> (12 + 9 * level)) & (ENTRIES - 1);
}

/* The page table (level 0) that maps addr, made if need be. */
static struct pt *pt_get(struct vm *vm, uint64_t addr)
{
	struct pt *t = vm->pml4;
	for (int level = LEVELS - 1; level > 0; level--) {
		unsigned i = index_of(addr, level);
		if (!t->child[i]) {
			struct pt *c = pt_new(level - 1, scratch[level - 1]);
			if (!c)
				return NULL;
			t->child[i] = c;
			t->va[i] = c->dma | PTE_PRESENT | PTE_RW;
			flush(&t->va[i], sizeof(t->va[i]));
		}
		t = t->child[i];
	}
	return t;
}

/* The page table that maps addr, if there is one. */
static struct pt *pt_find(struct vm *vm, uint64_t addr)
{
	struct pt *t = vm->pml4;
	for (int level = LEVELS - 1; level > 0 && t; level--)
		t = t->child[index_of(addr, level)];
	return t;
}

/* ------------------------------------------------ the address spaces */

struct vm *vm_new(void *owner)
{
	struct vm *vm = calloc(1, sizeof(*vm));
	if (!vm || scratch_init() < 0 || !(vm->pml4 = pt_new(LEVELS - 1, scratch[LEVELS - 1]))) {
		free(vm);
		return NULL;
	}
	vm->refs = 1;
	vm->owner = owner;
	return vm;
}

uint64_t vm_pml4(struct vm *vm)
{
	return vm->pml4->dma;
}

void vm_get(struct vm *vm)
{
	vm->refs++;
}

/* Out of the address space, and the buffer's list (its entries are the caller's). */
/* The closed buffers' vmas, each holding its address space, until their batches are done. */
static struct vma *closing;

static void vma_free(struct vma *v)
{
	struct gem *g = v->bo ? v->bo->priv : NULL;
	for (struct vma **p = g ? &g->vmas : &closing; *p; p = &(*p)->bo_next)
		if (*p == v) {
			*p = v->bo_next;
			break;
		}
	if (v->next)
		v->next->prev = v->prev;
	*v->prev = v->next;
	free(v);
}

/* v's buffer is closed while request seqno uses it: v stays (closing) until that is done. */
static void vma_close(struct vma *v, uint32_t seqno)
{
	struct gem *g = v->bo->priv;
	for (struct vma **p = &g->vmas; *p; p = &(*p)->bo_next)
		if (*p == v) {
			*p = v->bo_next;
			break;
		}
	v->bo = NULL;
	v->seqno = seqno;
	v->bo_next = closing;
	closing = v;
	vm_get(v->vm);
}

void vm_put(struct vm *vm)
{
	if (--vm->refs > 0)
		return;
	while (vm->vmas)
		vma_free(vm->vmas);
	pt_free(vm->pml4, LEVELS - 1);
	free(vm);
}

/* Point [addr, addr + size) at the scratch page again. */
static void unmap(struct vm *vm, uint64_t addr, uint64_t size)
{
	for (uint64_t a = addr, end = addr + size; a < end; ) {
		struct pt *t = pt_find(vm, a);
		uint64_t run = (ENTRIES - index_of(a, 0)) * (uint64_t)PAGE;
		if (run > end - a)
			run = end - a;
		if (t) {
			unsigned i = index_of(a, 0), n = run / PAGE;
			for (unsigned j = 0; j < n; j++)
				t->va[i + j] = scratch[0];
			flush(&t->va[i], n * sizeof(uint64_t));
		}
		a += run;
	}
}

/* The buffer's pages at [addr, addr + its size). */
static int map(struct vm *vm, struct drm_bo *bo, uint64_t addr)
{
	uint64_t dma[ENTRIES];
	uint64_t bits = PTE_PRESENT | PTE_RW | (((struct gem *)bo->priv)->scanout ? PTE_UC : 0);
	for (uint64_t off = 0; off < bo->size; ) {
		struct pt *t = pt_get(vm, addr + off);
		if (!t)
			return -ENOMEM;
		unsigned i = index_of(addr + off, 0), n = ENTRIES - i;
		if ((uint64_t)n * PAGE > bo->size - off)
			n = (bo->size - off) / PAGE;
		if (sys_memobj_pages(bo->memobj, off / PAGE, dma, n, i915_dma_res) != n)
			return -EIO;
		for (unsigned j = 0; j < n; j++)
			t->va[i + j] = dma[j] | bits;
		flush(&t->va[i], n * sizeof(uint64_t));
		off += (uint64_t)n * PAGE;
	}
	return 0;
}

int vm_bind(struct vm *vm, struct drm_bo *bo, uint64_t addr)
{
	struct gem *g = bo->priv;
	if (addr % PAGE || addr >= 1ull << ADDR_BITS || bo->size > (1ull << ADDR_BITS) - addr)
		return -EINVAL;
	for (struct vma *v = g->vmas; v; v = v->bo_next)
		if (v->vm == vm) {
			if (v->addr == addr)
				return 0;
			unmap(vm, v->addr, v->size);    /* (moved: iris does not) */
			vma_free(v);
			break;
		}
	/* (A closed buffer's place, taken: its entries are written over, not unmapped later.) */
	for (struct vma *v = closing, *next; v; v = next) {
		next = v->bo_next;
		if (v->vm == vm && v->addr < addr + bo->size && addr < v->addr + v->size) {
			vma_free(v);
			vm_put(vm);
		}
	}
	struct vma *v = malloc(sizeof(*v));
	if (!v)
		return -ENOMEM;
	int err = map(vm, bo, addr);
	if (err) {
		unmap(vm, addr, bo->size);
		free(v);
		return err;
	}
	*v = (struct vma){ .vm = vm, .bo = bo, .addr = addr, .size = bo->size, .bo_next = g->vmas,
			   .next = vm->vmas, .prev = &vm->vmas };
	if (vm->vmas)
		vm->vmas->prev = &v->next;
	vm->vmas = v;
	g->vmas = v;
	return 0;
}

void vm_close(void *owner, struct drm_bo *bo)
{
	struct gem *g = bo->priv;
	for (struct vma *v = g->vmas, *next; v; v = next) {
		next = v->bo_next;
		if (v->vm->owner != owner)
			continue;
		if (g->seqno && !engine_done(g->seqno)) {
			vma_close(v, g->seqno);
			continue;
		}
		unmap(v->vm, v->addr, v->size);
		vma_free(v);
	}
}

/* (The next request invalidates the GPU's TLBs: it sees them then.) */
void vm_remap(struct drm_bo *bo)
{
	for (struct vma *v = ((struct gem *)bo->priv)->vmas; v; v = v->bo_next)
		map(v->vm, bo, v->addr);        /* (its tables are there: it cannot fail) */
}

void vm_retired(void)
{
	for (struct vma *v = closing, *next; v; v = next) {
		next = v->bo_next;
		if (!engine_done(v->seqno))
			continue;
		struct vm *vm = v->vm;
		unmap(vm, v->addr, v->size);
		vma_free(v);
		vm_put(vm);
	}
}
