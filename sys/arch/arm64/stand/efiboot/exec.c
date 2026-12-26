/*
 * AArch64 handoff: build the kernel's page tables and jump to it.
 *
 * TTBR0 maps RAM to itself (2 MiB blocks), so that the loader keeps
 * running once its tables are in; TTBR1 maps RAM at BOOT_HHDM_BASE in
 * the same way, the kernel image with 4 KiB pages at its link address,
 * and the firmware's serial console (from ACPI's SPCR) as device memory
 * at BOOT_HHDM_BASE + its physical address, as is the framebuffer if it
 * is not in RAM (QEMU's ramfb is).  Only RAM is mapped as memory: the processor may read normal memory ahead of the program,
 * which device registers do not survive.
 *
 * The kernel is entered at EL1 with the MMU and caches on, interrupts
 * masked and x0 = the bootinfo, through the direct map.
 */
#include <sys/bootinfo.h>
#include <dev/acpi/acpireg.h>
#include <machine/armreg.h>
#include <stand/efiboot/efi.h>
#include <stand/efiboot/efiboot.h>

#define MIB2 (2ull << 20)

static uint64_t *ttbr0, *ttbr1;
static uint64_t kernel_phys, kernel_size;

static unsigned idx(uint64_t va, int level)
{
	return (va >> (12 + 9 * level)) & 511;
}

/* The table below entry idx of t, made if not there.  (Firmware maps RAM 1:1.) */
static uint64_t *next_table(uint64_t *t, unsigned i)
{
	if (!(t[i] & PTE_VALID)) {
		uint64_t phys;
		alloc_pages(1, &phys);
		t[i] = phys | PTE_VALID | PTE_TABLE;
	}
	return (uint64_t *)(t[i] & PTE_ADDR);
}

static void map_block(uint64_t *root, uint64_t va, uint64_t pa, uint64_t attr)
{
	uint64_t *t = next_table(next_table(root, idx(va, 3)), idx(va, 2));
	t[idx(va, 1)] = pa | PTE_VALID | PTE_AF | attr | PTE_UXN;
}

/* Is pa in RAM, by the firmware's map? */
static bool in_ram(uint64_t pa, const struct efi_memory_descriptor *map, uint64_t count,
		   uint64_t dsz)
{
	for (uint64_t i = 0; i < count; i++) {
		const EFI_MEMORY_DESCRIPTOR *d = EFI_DESC(map, i, dsz);
		if (efi_is_ram(d->type) && pa >= d->physical_start &&
		    pa < d->physical_start + d->number_of_pages * PAGE_SIZE)
			return true;
	}
	return false;
}

static void map_page(uint64_t *root, uint64_t va, uint64_t pa, uint64_t attr)
{
	uint64_t *t = root;
	for (int level = 3; level > 0; level--)
		t = next_table(t, idx(va, level));
	t[idx(va, 0)] = pa | PTE_VALID | PTE_TABLE | PTE_AF | attr | PTE_UXN;
}

/* An ACPI table, by signature, from the XSDT (or nothing). */
static const struct acpi_table_header *acpi_table(uint64_t rsdp_phys, const char sig[4])
{
	const struct acpi_rsdp *rsdp = (const void *)rsdp_phys;
	if (!rsdp || rsdp->revision < 2 || !rsdp->xsdt_address)
		return NULL;
	const struct acpi_table_header *xsdt = (const void *)rsdp->xsdt_address;
	const uint8_t *entries = (const uint8_t *)(xsdt + 1);
	unsigned n = (xsdt->length - sizeof(*xsdt)) / 8;
	for (unsigned i = 0; i < n; i++) {
		uint64_t pa;
		memcpy(&pa, entries + i * 8, 8);        /* (not aligned) */
		const struct acpi_table_header *t = (const void *)pa;
		if (!memcmp(t->signature, sig, 4))
			return t;
	}
	return NULL;
}

/* The firmware's serial console, if it is a PL011 in memory. */
static void find_serial(struct bootinfo *bi)
{
	const struct acpi_spcr *spcr = (const void *)acpi_table(bi->acpi_rsdp, "SPCR");
	if (!spcr || spcr->hdr.length < sizeof(*spcr) || spcr->interface != SPCR_PL011 ||
	    spcr->base.space != ACPI_GAS_MEMORY || !spcr->base.address) {
		log("inix-boot: no PL011 serial console in the SPCR\n");
		return;
	}
	bi->serial.type = BOOT_SERIAL_PL011;
	bi->serial.base = spcr->base.address;
	bi->serial.irq = spcr->gsiv;
}

void arch_prepare_paging(struct bootinfo *bi, uint64_t kvirt,
			 const struct efi_memory_descriptor *map, uint64_t count, uint64_t dsz)
{
	uint64_t el;
	__asm__ volatile("mrs %0, CurrentEL" : "=r"(el));
	if (((el >> 2) & 3) != 1)
		fatal("the kernel runs at EL1, but the firmware left the CPU at another level",
		      (el >> 2) & 3);

	ttbr0 = alloc_pages(1, NULL);
	ttbr1 = alloc_pages(1, NULL);
	find_serial(bi);

	for (uint64_t i = 0; i < count; i++) {
		const EFI_MEMORY_DESCRIPTOR *d = EFI_DESC(map, i, dsz);
		if (!efi_is_ram(d->type))
			continue;
		uint64_t end = d->physical_start + d->number_of_pages * PAGE_SIZE;
		for (uint64_t pa = d->physical_start & ~(MIB2 - 1); pa < end; pa += MIB2) {
			map_block(ttbr0, pa, pa, PTE_SH_IS | PTE_ATTR(ATTR_NORMAL));
			map_block(ttbr1, BOOT_HHDM_BASE + pa, pa, PTE_SH_IS | PTE_ATTR(ATTR_NORMAL));
		}
	}
	const struct boot_framebuffer *fb = &bi->fb;
	if (fb->phys && !in_ram(fb->phys, map, count, dsz))
		for (uint64_t pa = fb->phys & ~(MIB2 - 1); pa < fb->phys + fb->size; pa += MIB2)
			map_block(ttbr1, BOOT_HHDM_BASE + pa, pa, PTE_ATTR(ATTR_DEVICE) | PTE_PXN);

	kernel_phys = bi->kernel_phys;
	kernel_size = bi->kernel_size;
	for (uint64_t off = 0; off < kernel_size; off += PAGE_SIZE)
		map_page(ttbr1, kvirt + off, kernel_phys + off, PTE_SH_IS | PTE_ATTR(ATTR_NORMAL));
	if (bi->serial.base) {
		uint64_t pa = bi->serial.base & ~(PAGE_SIZE - 1);
		map_page(ttbr1, BOOT_HHDM_BASE + pa, pa, PTE_ATTR(ATTR_DEVICE) | PTE_PXN);
	}
}

/*
 * The kernel's code was written through the data caches: it is cleaned
 * from them, and the instruction caches emptied, before it runs.
 */
static void sync_kernel(void)
{
	uint64_t ctr;
	__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
	uint64_t line = 4ull << ((ctr >> 16) & 0xf);
	for (uint64_t a = kernel_phys; a < kernel_phys + kernel_size; a += line)
		__asm__ volatile("dc cvau, %0" : : "r"(a) : "memory");
	__asm__ volatile("dsb ish; ic iallu; dsb ish; isb" ::: "memory");
}

/*
 * The firmware's memory types (MAIR) differ from the kernel's, so the
 * switch is made with the MMU off: no memory is touched in between, so
 * the data in the caches stays good, and the tables are walked through
 * them (TCR: cacheable walks).
 */
void arch_enter_kernel(uint64_t entry, uint64_t bootinfo_phys)
{
	uint64_t mmfr0;
	__asm__ volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(mmfr0));
	register uint64_t x0 __asm__("x0") = BOOT_HHDM_BASE + bootinfo_phys;
	register uint64_t x1 __asm__("x1") = entry;
	register uint64_t x2 __asm__("x2") = MAIR_INIX;
	register uint64_t x3 __asm__("x3") = TCR_INIX | TCR_IPS(mmfr0 & 7);
	register uint64_t x4 __asm__("x4") = (uint64_t)ttbr0;
	register uint64_t x5 __asm__("x5") = (uint64_t)ttbr1;
	register uint64_t x6 __asm__("x6") = SCTLR_RES1 | SCTLR_M | SCTLR_C | SCTLR_I;

	sync_kernel();
	__asm__ volatile(
		"msr	daifset, #0xf\n\t"
		"mrs	x7, sctlr_el1\n\t"
		"bic	x7, x7, #1\n\t"         /* M */
		"bic	x7, x7, #4\n\t"         /* C */
		"msr	sctlr_el1, x7\n\t"
		"isb\n\t"
		"msr	mair_el1, x2\n\t"
		"msr	tcr_el1, x3\n\t"
		"msr	ttbr0_el1, x4\n\t"
		"msr	ttbr1_el1, x5\n\t"
		"isb\n\t"
		"tlbi	vmalle1\n\t"
		"dsb	nsh\n\t"
		"isb\n\t"
		"msr	sctlr_el1, x6\n\t"
		"isb\n\t"
		"br	x1"
		: : "r"(x0), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x6)
		: "x7", "memory");
	__builtin_unreachable();
}
