/*
 * Inix UEFI bootloader.
 *
 * Steps:
 *   1. read \inix\inix (the kernel) and \inix\initrd.tar from the boot volume,
 *   2. load the kernel's PT_LOAD segments into physically contiguous memory,
 *   3. collect the framebuffer, ACPI RSDP and memory map into a bootinfo,
 *   4. build page tables (arch code), exit boot services and jump.
 *
 * Everything the kernel must keep is allocated as EfiLoaderData and also
 * listed explicitly in the bootinfo (see sys/sys/bootinfo.h).
 */
#include <stdarg.h>
#include <stdbool.h>
#include <sys/bootinfo.h>
#include <sys/exec_elf.h>
#include "efi.h"
#include "efiboot.h"
#include <lib/libc/format.h>

#define KERNEL_PATH u"\\inix\\inix"
#define INITRD_PATH u"\\inix\\initrd.tar"

static EFI_SYSTEM_TABLE *st;
static EFI_BOOT_SERVICES *bs;

/* ---------------------------------------------------------------- output */

static void con_putc(void *ctx, char c)
{
	CHAR16 buf[3] = { (CHAR16)c, 0, 0 };
	if (c == '\n') {
		buf[0] = '\r';
		buf[1] = '\n';
	}
	st->con_out->output_string(st->con_out, buf);
}

void log(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vformat(con_putc, NULL, fmt, ap);
	va_end(ap);
}

void fatal(const char *msg, EFI_STATUS status)
{
	log("inix-boot: %s (status %lx)\n", msg, (unsigned long)status);
	for (;;)
		bs->stall(1000000);
}

/* ---------------------------------------------------------------- memory */

/* Allocate zeroed, page aligned memory.  Firmware identity maps all RAM. */
void *alloc_pages(uint64_t count, uint64_t *phys)
{
	uint64_t addr;
	EFI_STATUS s = bs->allocate_pages(AllocateAnyPages, EfiLoaderData, count, &addr);
	if (EFI_ERROR(s))
		fatal("out of memory", s);
	memset((void *)addr, 0, count * PAGE_SIZE);
	if (phys)
		*phys = addr;
	return (void *)addr;
}

static bool guid_eq(const EFI_GUID *a, const EFI_GUID *b)
{
	return memcmp(a, b, sizeof(*a)) == 0;
}

/* ----------------------------------------------------------------- files */

static EFI_FILE_PROTOCOL *open_boot_volume(EFI_HANDLE image)
{
	static const EFI_GUID li_guid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
	static const EFI_GUID fs_guid = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;
	EFI_LOADED_IMAGE_PROTOCOL *li;
	EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs;
	EFI_FILE_PROTOCOL *root;
	EFI_STATUS s;

	s = bs->handle_protocol(image, &li_guid, (void **)&li);
	if (EFI_ERROR(s))
		fatal("no loaded image protocol", s);
	s = bs->handle_protocol(li->device_handle, &fs_guid, (void **)&fs);
	if (EFI_ERROR(s))
		fatal("boot device has no file system", s);
	s = fs->open_volume(fs, &root);
	if (EFI_ERROR(s))
		fatal("cannot open boot volume", s);
	return root;
}

/*
 * Read a whole file into freshly allocated pages.  Returns NULL if the file
 * does not exist and 'optional' is set.
 */
static void *read_file(EFI_FILE_PROTOCOL *root, const CHAR16 *path,
		       uint64_t *size, uint64_t *phys, bool optional)
{
	static const EFI_GUID info_guid = EFI_FILE_INFO_GUID;
	EFI_FILE_PROTOCOL *f;
	EFI_STATUS s;
	union {
		EFI_FILE_INFO info;
		uint8_t raw[512];
	} info;
	UINTN len = sizeof(info);

	s = root->open(root, &f, path, EFI_FILE_MODE_READ, 0);
	if (EFI_ERROR(s)) {
		if (optional)
			return NULL;
		fatal("cannot open a boot file", s);
	}
	s = f->get_info(f, &info_guid, &len, &info);
	if (EFI_ERROR(s))
		fatal("cannot stat a boot file", s);

	*size = info.info.file_size;
	void *buf = alloc_pages(PAGES(*size ? *size : 1), phys);
	len = *size;
	s = f->read(f, &len, buf);
	if (EFI_ERROR(s) || len != *size)
		fatal("cannot read a boot file", s);
	f->close(f);
	return buf;
}

/* ---------------------------------------------------------------- kernel */

/*
 * Copy the kernel's loadable segments into one physically contiguous block.
 * Returns the entry point; fills in the virtual base, physical base and size.
 */
static uint64_t load_kernel(const void *file, uint64_t size, uint64_t *vbase,
			    uint64_t *pbase, uint64_t *span)
{
	const Elf64_Ehdr *eh = file;
	const Elf64_Phdr *ph;
	uint64_t lo = ~0ull, hi = 0;

	if (size < sizeof(*eh) || eh->e_magic != ELF_MAGIC || eh->e_class != ELFCLASS64 ||
	    eh->e_machine != ELF_MACHINE_NATIVE || eh->e_type != ET_EXEC)
		fatal("the kernel is not a valid kernel image", EFI_LOAD_ERROR);

	ph = (const Elf64_Phdr *)((const uint8_t *)file + eh->e_phoff);
	for (int i = 0; i < eh->e_phnum; i++) {
		if (ph[i].p_type != PT_LOAD)
			continue;
		if (ph[i].p_vaddr < lo)
			lo = ph[i].p_vaddr;
		if (ph[i].p_vaddr + ph[i].p_memsz > hi)
			hi = ph[i].p_vaddr + ph[i].p_memsz;
	}
	if (lo >= hi)
		fatal("the kernel has no loadable segments", EFI_LOAD_ERROR);
	lo &= ~(PAGE_SIZE - 1);
	hi = (hi + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);

	uint8_t *mem = alloc_pages((hi - lo) / PAGE_SIZE, pbase);
	for (int i = 0; i < eh->e_phnum; i++) {
		if (ph[i].p_type != PT_LOAD)
			continue;
		if (ph[i].p_offset + ph[i].p_filesz > size)
			fatal("the kernel is truncated", EFI_LOAD_ERROR);
		/* The rest of the segment (.bss) is already zero. */
		memcpy(mem + (ph[i].p_vaddr - lo),
		       (const uint8_t *)file + ph[i].p_offset, ph[i].p_filesz);
	}
	*vbase = lo;
	*span = hi - lo;
	return eh->e_entry;
}

/* ----------------------------------------------------------- framebuffer */

static int mask_shift(uint32_t mask)
{
	return mask ? __builtin_ctz(mask) : 0;
}

static void setup_framebuffer(struct boot_framebuffer *fb)
{
	static const EFI_GUID gop_guid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
	EFI_GRAPHICS_OUTPUT_PROTOCOL *gop;

	if (EFI_ERROR(bs->locate_protocol(&gop_guid, NULL, (void **)&gop))) {
		log("inix-boot: no graphics output, continuing without a display\n");
		return;
	}

#if CONFIG_BOOT_FB_WIDTH > 0 && CONFIG_BOOT_FB_HEIGHT > 0
	/* Look for the requested resolution; keep the current mode otherwise. */
	for (uint32_t m = 0; m < gop->mode->max_mode; m++) {
		EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info;
		UINTN isz;
		if (EFI_ERROR(gop->query_mode(gop, m, &isz, &info)))
			continue;
		if (info->horizontal_resolution == CONFIG_BOOT_FB_WIDTH &&
		    info->vertical_resolution == CONFIG_BOOT_FB_HEIGHT &&
		    info->pixel_format != PixelBltOnly) {
			gop->set_mode(gop, m);
			break;
		}
	}
#endif

	EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info = gop->mode->info;
	switch (info->pixel_format) {
	case PixelRedGreenBlueReserved8BitPerColor:
		fb->red_shift = 0, fb->green_shift = 8, fb->blue_shift = 16;
		break;
	case PixelBlueGreenRedReserved8BitPerColor:
		fb->red_shift = 16, fb->green_shift = 8, fb->blue_shift = 0;
		break;
	case PixelBitMask:
		fb->red_shift = mask_shift(info->red_mask);
		fb->green_shift = mask_shift(info->green_mask);
		fb->blue_shift = mask_shift(info->blue_mask);
		break;
	default:
		log("inix-boot: framebuffer is not linear, continuing without it\n");
		return;
	}
	fb->phys = gop->mode->frame_buffer_base;
	fb->size = gop->mode->frame_buffer_size;
	fb->width = info->horizontal_resolution;
	fb->height = info->vertical_resolution;
	fb->pitch = info->pixels_per_scan_line * 4;
}

static uint64_t find_rsdp(void)
{
	static const EFI_GUID acpi20 = EFI_ACPI_20_TABLE_GUID;
	static const EFI_GUID acpi10 = EFI_ACPI_10_TABLE_GUID;
	uint64_t rsdp = 0;

	for (UINTN i = 0; i < st->number_of_table_entries; i++) {
		EFI_CONFIGURATION_TABLE *t = &st->configuration_table[i];
		if (guid_eq(&t->vendor_guid, &acpi20))
			return (uint64_t)t->vendor_table;
		if (guid_eq(&t->vendor_guid, &acpi10))
			rsdp = (uint64_t)t->vendor_table;
	}
	return rsdp;
}

/* ------------------------------------------------------------ memory map */

static uint32_t convert_type(uint32_t efi_type)
{
	switch (efi_type) {
	case EfiConventionalMemory:
	case EfiBootServicesCode:
	case EfiBootServicesData:
		return BOOT_MEM_USABLE;
	case EfiLoaderCode:
	case EfiLoaderData:
		return BOOT_MEM_RECLAIMABLE;
	case EfiACPIReclaimMemory:
		return BOOT_MEM_ACPI_RECLAIM;
	case EfiACPIMemoryNVS:
		return BOOT_MEM_ACPI_NVS;
	default:
		return BOOT_MEM_RESERVED;
	}
}

static bool is_ram(uint32_t efi_type)
{
	return efi_type != EfiMemoryMappedIO && efi_type != EfiMemoryMappedIOPortSpace &&
	       efi_type != EfiReservedMemoryType && efi_type != EfiUnusableMemory;
}

#define DESC(map, i, dsz) ((EFI_MEMORY_DESCRIPTOR *)((uint8_t *)(map) + (i) * (dsz)))

/*
 * The time of day from the firmware's clock, as seconds since 1970 (UTC),
 * or 0 if it has none.  A clock without a time zone is taken to be UTC.
 */
static int64_t boot_time(void)
{
	EFI_TIME t;
	if (st->runtime_services->get_time(&t, NULL) != EFI_SUCCESS || t.year < 1970 ||
	    t.month < 1 || t.month > 12 || t.day < 1 || t.day > 31)
		return 0;

	/* Days since 1970-01-01 (Hinnant's days_from_civil). */
	int64_t y = t.year - (t.month <= 2);
	int64_t era = y / 400, yoe = y - era * 400;
	int64_t doy = (153 * (t.month > 2 ? t.month - 3 : t.month + 9) + 2) / 5 + t.day - 1;
	int64_t days = era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
	int64_t secs = days * 86400 + t.hour * 3600 + t.minute * 60 + t.second;
	if (t.time_zone != EFI_UNSPECIFIED_TIMEZONE)
		secs += t.time_zone * 60;
	return secs;
}

/*
 * Turn the firmware memory map into a sorted, merged bootinfo map.
 * Runs after ExitBootServices, so it must not call the firmware.
 */
static uint32_t build_mem_map(struct boot_mem_range *out, uint32_t cap,
			      EFI_MEMORY_DESCRIPTOR *map, UINTN count, UINTN dsz)
{
	uint32_t n = 0;

	for (UINTN i = 0; i < count && n < cap; i++) {
		EFI_MEMORY_DESCRIPTOR *d = DESC(map, i, dsz);
		struct boot_mem_range r = {
			.base = d->physical_start,
			.size = d->number_of_pages * PAGE_SIZE,
			.type = convert_type(d->type),
		};
		/* Insertion sort by base address: maps are short and mostly sorted. */
		uint32_t j = n++;
		while (j > 0 && out[j - 1].base > r.base) {
			out[j] = out[j - 1];
			j--;
		}
		out[j] = r;
	}

	/* Merge neighbours of the same type. */
	uint32_t m = 0;
	for (uint32_t i = 0; i < n; i++) {
		if (m && out[m - 1].type == out[i].type &&
		    out[m - 1].base + out[m - 1].size == out[i].base)
			out[m - 1].size += out[i].size;
		else
			out[m++] = out[i];
	}
	return m;
}

/* ------------------------------------------------------------------ main */

EFI_STATUS EFIAPI efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *systab)
{
	EFI_STATUS s;

	st = systab;
	bs = systab->boot_services;
	bs->set_watchdog_timer(0, 0, 0, NULL);
	log("Inix bootloader\n");

	/* Bootinfo lives in its own pages so the kernel can keep it. */
	uint64_t bi_phys;
	const uint64_t bi_pages = 4;
	struct bootinfo *bi = alloc_pages(bi_pages, &bi_phys);
	struct boot_mem_range *ranges = (struct boot_mem_range *)(bi + 1);
	uint32_t range_cap = (bi_pages * PAGE_SIZE - sizeof(*bi)) / sizeof(*ranges);
	bi->magic = BOOTINFO_MAGIC;
	bi->version = BOOTINFO_VERSION;
	bi->bootinfo_phys = bi_phys;
	bi->bootinfo_size = bi_pages * PAGE_SIZE;
	bi->mem_map = (uint64_t)ranges;   /* identity mapped: virtual == physical */

	/* Kernel and initial ramdisk. */
	EFI_FILE_PROTOCOL *root = open_boot_volume(image);
	uint64_t ksize, kfile_phys, kvbase;
	void *kfile = read_file(root, KERNEL_PATH, &ksize, &kfile_phys, false);
	uint64_t entry = load_kernel(kfile, ksize, &kvbase, &bi->kernel_phys, &bi->kernel_size);
	bs->free_pages(kfile_phys, PAGES(ksize));
	if (!read_file(root, INITRD_PATH, &bi->initrd_size, &bi->initrd_phys, true))
		log("inix-boot: no initrd found\n");
	log("kernel: %lu KiB at %lx, initrd: %lu KiB\n",
	    (unsigned long)bi->kernel_size / 1024, (unsigned long)bi->kernel_phys,
	    (unsigned long)bi->initrd_size / 1024);

	setup_framebuffer(&bi->fb);
	bi->acpi_rsdp = find_rsdp();
	bi->boot_time = boot_time();

	/* Size the memory map, with room for the allocations made below. */
	UINTN map_size = 0, key, dsz;
	uint32_t dver;
	s = bs->get_memory_map(&map_size, NULL, &key, &dsz, &dver);
	if (s != EFI_BUFFER_TOO_SMALL)
		fatal("cannot query memory map", s);
	UINTN map_cap = map_size + 64 * dsz;
	EFI_MEMORY_DESCRIPTOR *map = alloc_pages(PAGES(map_cap), NULL);

	/* Find the top of RAM so the arch code knows how much to map. */
	map_size = map_cap;
	s = bs->get_memory_map(&map_size, map, &key, &dsz, &dver);
	if (EFI_ERROR(s))
		fatal("cannot read memory map", s);
	uint64_t ram_top = 0;
	for (UINTN i = 0; i < map_size / dsz; i++) {
		EFI_MEMORY_DESCRIPTOR *d = DESC(map, i, dsz);
		uint64_t end = d->physical_start + d->number_of_pages * PAGE_SIZE;
		if (is_ram(d->type) && end > ram_top)
			ram_top = end;
	}
	arch_prepare_paging(ram_top, kvbase, bi->kernel_phys, bi->kernel_size);

	/*
	 * Exit boot services.  The map key changes whenever memory is
	 * allocated, so fetch the map right before exiting and retry if
	 * the firmware changed it behind our back.
	 */
	for (int tries = 0;; tries++) {
		map_size = map_cap;
		s = bs->get_memory_map(&map_size, map, &key, &dsz, &dver);
		if (!EFI_ERROR(s))
			s = bs->exit_boot_services(image, key);
		if (!EFI_ERROR(s))
			break;
		if (tries == 3)
			fatal("cannot exit boot services", s);
	}

	/* From here on there is no firmware: no output, no allocation. */
	bi->mem_count = build_mem_map(ranges, range_cap, map, map_size / dsz, dsz);
	arch_enter_kernel(entry, bi_phys);
}
