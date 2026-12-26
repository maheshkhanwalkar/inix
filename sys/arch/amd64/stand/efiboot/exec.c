/*
 * x86_64 handoff: build 4-level page tables for the kernel and jump to it.
 *
 * RAM (at least the low 4 GiB) is mapped twice with 2 MiB pages: identity
 * mapped, so the loader keeps running after the CR3 switch, and at
 * BOOT_HHDM_BASE for the kernel.  Both share the same page directories.
 * The kernel image is mapped with 4 KiB pages at its link address.  The
 * framebuffer is in the direct map too, uncached, wherever it is (a
 * graphics card's may be far above RAM).
 */
#include <sys/bootinfo.h>
#include <stand/efiboot/efi.h>
#include <stand/efiboot/efiboot.h>

#define PTE_P   (1ull << 0)
#define PTE_W   (1ull << 1)
#define PTE_PWT (1ull << 3)
#define PTE_PCD (1ull << 4)
#define PTE_PS  (1ull << 7)
#define PTE_ADDR 0x000ffffffffff000ull

#define GIB (1ull << 30)
#define MIB2 (2ull << 20)

static uint64_t *pml4;

static uint64_t *next_table(uint64_t *table, unsigned idx)
{
	if (!(table[idx] & PTE_P)) {
		uint64_t phys;
		alloc_pages(1, &phys);
		table[idx] = phys | PTE_P | PTE_W;
	}
	return (uint64_t *)(table[idx] & PTE_ADDR);
}

static unsigned idx(uint64_t va, int level)
{
	return (va >> (12 + 9 * level)) & 511;
}

void arch_prepare_paging(struct bootinfo *bi, uint64_t kvirt,
			 const struct efi_memory_descriptor *map, uint64_t count, uint64_t dsz)
{
	uint64_t phys, kphys = bi->kernel_phys, ksize = bi->kernel_size;
	pml4 = alloc_pages(1, &phys);

	uint64_t ram_top = 0;
	for (uint64_t i = 0; i < count; i++) {
		const EFI_MEMORY_DESCRIPTOR *d = EFI_DESC(map, i, dsz);
		uint64_t end = d->physical_start + d->number_of_pages * PAGE_SIZE;
		if (efi_is_ram(d->type) && end > ram_top)
			ram_top = end;
	}

	if (ram_top < 4 * GIB)
		ram_top = 4 * GIB;
	ram_top = (ram_top + GIB - 1) & ~(GIB - 1);

	/* One page directory per GiB, shared by both mappings. */
	for (uint64_t gb = 0; gb < ram_top; gb += GIB) {
		uint64_t pd_phys;
		uint64_t *pd = alloc_pages(1, &pd_phys);
		for (int i = 0; i < 512; i++)
			pd[i] = (gb + i * MIB2) | PTE_P | PTE_W | PTE_PS;

		uint64_t hhdm = BOOT_HHDM_BASE + gb;
		next_table(pml4, idx(gb, 3))[idx(gb, 2)] = pd_phys | PTE_P | PTE_W;
		next_table(pml4, idx(hhdm, 3))[idx(hhdm, 2)] = pd_phys | PTE_P | PTE_W;
	}

	/* (Below ram_top, it is mapped already: the MTRRs keep it uncached.) */
	const struct boot_framebuffer *fb = &bi->fb;
	for (uint64_t pa = fb->phys & ~(MIB2 - 1); fb->phys && pa < fb->phys + fb->size;
	     pa += MIB2) {
		if (pa < ram_top)
			continue;
		uint64_t va = BOOT_HHDM_BASE + pa;
		uint64_t *pd = next_table(next_table(pml4, idx(va, 3)), idx(va, 2));
		pd[idx(va, 1)] = pa | PTE_P | PTE_W | PTE_PS | PTE_PCD | PTE_PWT;
	}

	for (uint64_t off = 0; off < ksize; off += PAGE_SIZE) {
		uint64_t va = kvirt + off;
		uint64_t *t = pml4;
		for (int level = 3; level > 0; level--)
			t = next_table(t, idx(va, level));
		t[idx(va, 0)] = (kphys + off) | PTE_P | PTE_W;
	}
}

void arch_enter_kernel(uint64_t entry, uint64_t bootinfo_phys)
{
	uint64_t bi = BOOT_HHDM_BASE + bootinfo_phys;

	__asm__ volatile(
		"cli\n\t"
		"mov %0, %%cr3\n\t"
		"mov %1, %%rdi\n\t"
		"jmp *%2"
		: : "r"(pml4), "r"(bi), "r"(entry) : "rdi", "memory");
	__builtin_unreachable();
}
