/*
 * Inix UEFI bootloader.
 *
 * Steps:
 *   1. read \inix\loader.conf's settings, if there is one, and the kernel
 *      (\inix\inix) and \inix\initrd.tar, or those it names, from the
 *      boot volume,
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

#define BOOT_DIR    u"\\inix\\"
#define CONF_PATH   u"\\inix\\loader.conf"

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

/*
 * Find the GPT partition a device is, from its device path, so that the
 * system can tell its boot disk among the others: guid gets its unique
 * GUID, or stays zero.
 */
static void boot_partition(EFI_HANDLE device, uint8_t guid[16])
{
	static const EFI_GUID dp_guid = EFI_DEVICE_PATH_PROTOCOL_GUID;
	const EFI_DEVICE_PATH_PROTOCOL *dp;

	if (EFI_ERROR(bs->handle_protocol(device, &dp_guid, (void **)&dp)))
		return;
	for (int limit = 64; dp->type != DP_END && limit > 0; limit--) {
		unsigned len = dp->length[0] | dp->length[1] << 8;
		if (len < sizeof(*dp))
			return;
		if (dp->type == DP_MEDIA && dp->subtype == DP_MEDIA_HARD_DRIVE &&
		    len >= sizeof(HARDDRIVE_DEVICE_PATH)) {
			const HARDDRIVE_DEVICE_PATH *hd = (const HARDDRIVE_DEVICE_PATH *)dp;
			if (hd->mbr_type == 2 && hd->signature_type == 2)
				memcpy(guid, hd->signature, 16);
			return;
		}
		dp = (const EFI_DEVICE_PATH_PROTOCOL *)((const uint8_t *)dp + len);
	}
}

static EFI_FILE_PROTOCOL *open_boot_volume(EFI_HANDLE image, uint8_t boot_part[16])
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
	boot_partition(li->device_handle, boot_part);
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

/* The path of a file in \inix, by its name: path holds 64 characters. */
static void boot_path(CHAR16 *path, const char *name)
{
	size_t n = 0;

	for (const CHAR16 *d = BOOT_DIR; *d; d++)
		path[n++] = *d;
	for (; *name && n < 63; name++)
		path[n++] = (unsigned char)*name;
	path[n] = 0;
}

/*
 * Does line (to eol) set key?  If so, copy its value into val (of size
 * n), and say so.
 */
static bool setting(const char *line, const char *eol, const char *key, char *val, size_t n)
{
	size_t i = 0;

	for (; *key; key++, line++)
		if (line == eol || *line != *key)
			return false;
	if (line == eol || *line++ != '=' || line == eol)
		return false;
	while (line < eol && i < n - 1)
		val[i++] = *line++;
	val[i] = '\0';
	return true;
}

/*
 * \inix\loader.conf: settings, "name=value" a line, # for comments:
 * root=, the root file system's device, for init (struct bootinfo's
 * root); kernel= and initrd=, the files in \inix to boot in place of
 * inix and initrd.tar (inix.old and initrd.tar.old, which sysupgrade
 * leaves, say).
 */
static void read_conf(EFI_FILE_PROTOCOL *root, struct bootinfo *bi,
		      char *kernel, char *initrd, size_t n)
{
	uint64_t size, phys;
	const char *p = read_file(root, CONF_PATH, &size, &phys, true), *end = p + size;

	if (!p)
		return;
	while (p < end) {
		const char *line = p, *eol = p;
		while (eol < end && *eol != '\n')
			eol++;
		p = eol + 1;
		while (line < eol && (*line == ' ' || *line == '\t'))
			line++;
		while (eol > line && (eol[-1] == ' ' || eol[-1] == '\t' || eol[-1] == '\r'))
			eol--;
		if (setting(line, eol, "root", bi->root, sizeof(bi->root)))
			log("root: %s\n", bi->root);
		else if (setting(line, eol, "kernel", kernel, n))
			log("kernel: \\inix\\%s\n", kernel);
		else if (setting(line, eol, "initrd", initrd, n))
			log("initrd: \\inix\\%s\n", initrd);
	}
	bs->free_pages(phys, PAGES(size ? size : 1));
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

/*
 * The graphics output with a framebuffer: the first, of those the
 * firmware has, that is not drawn on by its calls alone (as its driver
 * for a virtio GPU is, where QEMU has one beside the display we use).
 * Without one with a framebuffer, the first.
 */
static EFI_GRAPHICS_OUTPUT_PROTOCOL *find_gop(void)
{
	static const EFI_GUID gop_guid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
	EFI_GRAPHICS_OUTPUT_PROTOCOL *gop, *first = NULL;
	EFI_HANDLE *handles;
	UINTN n;

	if (EFI_ERROR(bs->locate_handle_buffer(ByProtocol, &gop_guid, NULL, &n, &handles)))
		return NULL;
	for (UINTN i = 0; i < n; i++) {
		if (EFI_ERROR(bs->handle_protocol(handles[i], &gop_guid, (void **)&gop)))
			continue;
		if (!first)
			first = gop;
		if (gop->mode->info->pixel_format != PixelBltOnly && gop->mode->frame_buffer_base) {
			first = gop;
			break;
		}
	}
	bs->free_pool(handles);
	return first;
}

static void setup_framebuffer(struct boot_framebuffer *fb)
{
	EFI_GRAPHICS_OUTPUT_PROTOCOL *gop = find_gop();

	if (!gop) {
		log("inix-boot: no graphics output, continuing without a display\n");
		return;
	}

#if CONFIG_BOOT_FB_WIDTH > 0 && CONFIG_BOOT_FB_HEIGHT > 0
	/*
	 * Take the requested resolution, or else the largest that fits in it
	 * (QEMU's ramfb, on arm64, goes up to 1024x768); keep the current
	 * mode if none does.
	 */
	uint32_t best = UINT32_MAX;
	uint64_t best_area = 0;
	for (uint32_t m = 0; m < gop->mode->max_mode; m++) {
		EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info;
		UINTN isz;
		if (EFI_ERROR(gop->query_mode(gop, m, &isz, &info)) ||
		    info->pixel_format == PixelBltOnly ||
		    info->horizontal_resolution > CONFIG_BOOT_FB_WIDTH ||
		    info->vertical_resolution > CONFIG_BOOT_FB_HEIGHT)
			continue;
		uint64_t area = (uint64_t)info->horizontal_resolution * info->vertical_resolution;
		if (area > best_area) {
			best = m;
			best_area = area;
		}
	}
	if (best != UINT32_MAX && best != gop->mode->mode)
		gop->set_mode(gop, best);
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

bool efi_is_ram(uint32_t efi_type)
{
	return efi_type != EfiMemoryMappedIO && efi_type != EfiMemoryMappedIOPortSpace &&
	       efi_type != EfiReservedMemoryType && efi_type != EfiUnusableMemory;
}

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
		EFI_MEMORY_DESCRIPTOR *d = EFI_DESC(map, i, dsz);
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

	/*
	 * Pick the display mode first: changing it clears the screen, and the
	 * loader's messages should stay visible.
	 */
	setup_framebuffer(&bi->fb);
	log("Inix bootloader\n");

	/* Kernel and initial ramdisk. */
	EFI_FILE_PROTOCOL *root = open_boot_volume(image, bi->boot_part);
	char kernel[48] = "inix", initrd[48] = "initrd.tar";
	CHAR16 path[64];
	read_conf(root, bi, kernel, initrd, sizeof(kernel));
	uint64_t ksize, kfile_phys, kvbase;
	boot_path(path, kernel);
	void *kfile = read_file(root, path, &ksize, &kfile_phys, false);
	uint64_t entry = load_kernel(kfile, ksize, &kvbase, &bi->kernel_phys, &bi->kernel_size);
	bs->free_pages(kfile_phys, PAGES(ksize));
	boot_path(path, initrd);
	if (!read_file(root, path, &bi->initrd_size, &bi->initrd_phys, true))
		log("inix-boot: no initrd found\n");
	log("kernel: %lu KiB at %lx, initrd: %lu KiB\n",
	    (unsigned long)bi->kernel_size / 1024, (unsigned long)bi->kernel_phys,
	    (unsigned long)bi->initrd_size / 1024);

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

	/* The RAM there is, for the arch code to map. */
	map_size = map_cap;
	s = bs->get_memory_map(&map_size, map, &key, &dsz, &dver);
	if (EFI_ERROR(s))
		fatal("cannot read memory map", s);
	arch_prepare_paging(bi, kvbase, map, map_size / dsz, dsz);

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
