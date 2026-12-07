/*
 * Kernel entry point.  The architecture's entry code sets up a stack and
 * calls kmain() with the loader's struct bootinfo (see inix/bootinfo.h).
 */
#include <sys/machdep.h>
#include <sys/boot.h>
#include <sys/cons.h>
#include <vm/vm.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <machine/cpufunc.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <vm/vm_phys.h>
#include <sys/version.h>
#include <lib/libkern/libkern.h>

struct bootinfo boot_info;
struct boot_mem_range boot_mem[BOOT_MAX_MEM_RANGES];
paddr_t kernel_phys_base;

/* Copy the boot information into the kernel so loader memory can be reused. */
static void save_bootinfo(const struct bootinfo *bi)
{
	if (bi->magic != BOOTINFO_MAGIC || bi->version != BOOTINFO_VERSION)
		arch_halt();        /* nothing we can even print to yet */
	boot_info = *bi;
	if (boot_info.mem_count > BOOT_MAX_MEM_RANGES)
		boot_info.mem_count = BOOT_MAX_MEM_RANGES;
	memcpy(boot_mem, phys_to_virt(bi->mem_map),
	       boot_info.mem_count * sizeof(boot_mem[0]));
	kernel_phys_base = bi->kernel_phys;
}

static const char *mem_type_name(uint32_t type)
{
	static const char *const names[] = {
		[BOOT_MEM_USABLE] = "usable",
		[BOOT_MEM_RECLAIMABLE] = "loader",
		[BOOT_MEM_ACPI_RECLAIM] = "ACPI data",
		[BOOT_MEM_ACPI_NVS] = "ACPI NVS",
		[BOOT_MEM_RESERVED] = "reserved",
	};
	return type < ARRAY_SIZE(names) && names[type] ? names[type] : "?";
}

void kmain(struct bootinfo *bi)
{
	save_bootinfo(bi);
	arch_early_init();
	printf("%s %s (%s) booting\n", INIX_NAME, INIX_VERSION, CONFIG_ARCH);
	if (boot_info.fb.phys)
		printf("framebuffer: %ux%u at %#lx\n", boot_info.fb.width,
		       boot_info.fb.height, boot_info.fb.phys);
	printf("memory map:\n");
	for (uint32_t i = 0; i < boot_info.mem_count; i++)
		printf("  %016lx-%016lx %s\n", boot_mem[i].base,
		       boot_mem[i].base + boot_mem[i].size - 1,
		       mem_type_name(boot_mem[i].type));


	/* Memory management: page allocator, then our own page tables. */
	vm_phys_init();
	pmap_bootstrap();
	vm_phys_reclaim_boot_memory();

	if (boot_info.fb.phys)
		fbcon_init(&boot_info.fb, vm_map_device(boot_info.fb.phys,
							boot_info.fb.size, PMAP_WRITE_COMBINE));

	struct vm_phys_stats st;
	vm_phys_stats(&st);
	printf("memory: %zu KiB total, %zu KiB free\n",
	       st.total_pages * (PAGE_SIZE / 1024), st.free_pages * (PAGE_SIZE / 1024));

	cpu_startup();

	/* Temporary: let the clock tick for a second to prove interrupts work. */
	uint64_t start = nanouptime();
	sti();
	while (ticks < hz)
		hlt();
	cli();
	printf("clock: %lu ticks in %lu ms\n", ticks, (nanouptime() - start) / 1000000);
	panic("nothing more to do yet");
}
