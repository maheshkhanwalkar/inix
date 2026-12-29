/*
 * Kernel entry point.  The architecture's entry code sets up a stack and
 * calls kmain() with the loader's struct bootinfo (see inix/bootinfo.h).
 */
#include <sys/machdep.h>
#include <sys/boot.h>
#include <sys/cons.h>
#include <sys/devres.h>
#include <sys/iommu.h>
#include <sys/klog.h>
#include <vm/vm.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/sched.h>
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

/*
 * Find a file in the initrd, a POSIX ustar archive: a sequence of 512
 * byte headers, each followed by the file's data padded to 512 bytes.
 */
static bool initrd_lookup(const char *path, const void **data, size_t *size)
{
	const uint8_t *p = phys_to_virt(boot_info.initrd_phys);
	const uint8_t *end = p + boot_info.initrd_size;

	while (p + 512 <= end && p[0]) {
		const char *name = (const char *)p;
		size_t len = 0;
		for (int i = 124; i < 135 && p[i] >= '0' && p[i] <= '7'; i++)
			len = len * 8 + (p[i] - '0');
		while (name[0] == '.' && name[1] == '/')
			name += 2;
		if (strncmp(name, path, 100) == 0 && (p[156] == '0' || p[156] == 0)) {
			*data = p + 512;
			*size = len;
			return p + 512 + len <= end;
		}
		p += 512 + ALIGN_UP(len, 512);
	}
	return false;
}

/* Create the first user process from the initrd. */
static void start_init(void)
{
	const void *image;
	size_t size;
	uintptr_t entry, sp;

	if (!boot_info.initrd_size || !initrd_lookup(CONFIG_INIT_PATH, &image, &size))
		panic("cannot find %s in the initrd", CONFIG_INIT_PATH);

	rlimit_init(&proc0);            /* (init gets them) */
	struct proc *p = proc_create("init", P_DRIVER | P_CLOCK);
	if (!p)
		panic("cannot create init");
	p->p_pgid = p->p_pid;           /* the first process group */
	p->p_sid = p->p_pid;            /* ... and session */
	devres_give_roots(p);           /* all of the devices, to hand out */
	klog_give(p);                   /* ... and the right to log */
	int err = exec_load(p->p_vmspace, NULL, (uintptr_t)image, size, &entry);
	if (!err)
		err = exec_setup_stack(p, p->p_vmspace, NULL, 0, 0, &sp);
	if (err)
		panic("cannot load %s: error %d", CONFIG_INIT_PATH, err);
	struct thread *td = thread_alloc(p, "init", PRIO_DRIVER);
	if (!td)
		panic("cannot create init's thread");
	cpu_thread_set_user(td, entry, sp, sp, 0);    /* (an empty startup block: never NULL) */
	sched_add(td);
}

/*
 * The boot banner: the Inix owl, who keeps watch while the system starts,
 * and its name.  It is the first thing in the kernel log, so a console that
 * attaches later (the framebuffer) replays it too.  Kept under 50 columns
 * to fit any console.
 */
static void print_banner(void)
{
	static const char *const art[] = {
		"",
		"   /\\           /\\       ___       _",
		"   \\ `-._____.-' /      |_ _|_ __ (_)_  __",
		"    | .-.   .-. |        | || '_ \\| \\ \\/ /",
		"    |( o ) ( o )|        | || | | | |>  <",
		"    | `-' v `-' |       |___|_| |_|_/_/\\_\\",
		"    |  \\\\   //  |",
		"     \\  \\\\ //  /        " INIX_NAME " " INIX_VERSION " (" CONFIG_ARCH ")",
		"      `--m-m--'         a small microkernel",
		"",
	};

	for (size_t i = 0; i < ARRAY_SIZE(art); i++)
		log(LOG_NOTICE, "%s\n", art[i]);       /* (on the console, as boots go) */
}

void kmain(struct bootinfo *bi)
{
	save_bootinfo(bi);
	arch_early_init();
	kernel_lock();
	/* On the loader's mapping of the framebuffer, until ours (below). */
	if (boot_info.fb.phys)
		fbcon_init(&boot_info.fb, (void *)(BOOT_HHDM_BASE + boot_info.fb.phys));
	print_banner();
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
	fbcon_pause();                  /* (the loader's page tables go) */
	pmap_bootstrap();
	vm_phys_reclaim_boot_memory();
	if (boot_info.fb.phys)
		fbcon_remap(vm_map_device(boot_info.fb.phys, boot_info.fb.size,
					  PMAP_WRITE_COMBINE));

	struct vm_phys_stats st;
	vm_phys_stats(&st);
	printf("memory: %zu KiB total, %zu KiB free\n",
	       st.total_pages * (PAGE_SIZE / 1024), st.free_pages * (PAGE_SIZE / 1024));

	cpu_startup();

	thread_init();
	futex_init();
	sched_init();
#ifdef CONFIG_SMP
	cpu_boot_secondary_processors();
#endif
	iommu_init();                   /* (before any driver: init starts them) */

	start_init();

	/* The boot context becomes this CPU's idle thread. */
	sched_idle();
}
