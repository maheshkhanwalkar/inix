/*
 * Boot protocol between the Inix bootloader and the kernel.
 *
 * The loader enters the kernel with paging enabled and:
 *   - the kernel image mapped at the virtual addresses in its ELF headers,
 *   - all RAM mapped at BOOT_HHDM_BASE ("higher-half direct map"),
 *   - all RAM identity mapped (the kernel drops this mapping early),
 *   - the framebuffer, if any, mapped (uncached, or as device memory) at
 *     BOOT_HHDM_BASE + its physical address, for the kernel to draw on
 *     from its first instruction,
 *   - the first argument register pointing at a struct bootinfo through the
 *     direct map.
 *
 * Every address stored in struct bootinfo is a *physical* address.
 */
#ifndef _SYS_BOOTINFO_H_
#define _SYS_BOOTINFO_H_

#include <stdint.h>

#define BOOTINFO_MAGIC   0x544f4f4258494e49ull   /* "INIXBOOT" */
#define BOOTINFO_VERSION 6

#if defined(__x86_64__) || defined(__aarch64__)
#define BOOT_HHDM_BASE   0xffff800000000000ull
#endif

/* Memory map entry types. */
enum boot_mem_type {
	BOOT_MEM_USABLE       = 1, /* free RAM */
	BOOT_MEM_RECLAIMABLE  = 2, /* loader data: free once the kernel owns paging */
	BOOT_MEM_ACPI_RECLAIM = 3, /* ACPI tables: free after parsing */
	BOOT_MEM_ACPI_NVS     = 4, /* must be preserved */
	BOOT_MEM_RESERVED     = 5, /* firmware, MMIO, unusable */
};

struct boot_mem_range {
	uint64_t base;
	uint64_t size;
	uint32_t type;
	uint32_t reserved;
};

/* A linear 32-bit-per-pixel framebuffer. */
struct boot_framebuffer {
	uint64_t phys;          /* 0 if there is no framebuffer */
	uint64_t size;          /* bytes */
	uint32_t width;         /* pixels */
	uint32_t height;
	uint32_t pitch;         /* bytes per scan line */
	uint8_t  red_shift;     /* bit position of each 8-bit colour channel */
	uint8_t  green_shift;
	uint8_t  blue_shift;
	uint8_t  reserved;
};

/*
 * The firmware's serial console (ACPI's SPCR), where the loader found
 * one it knows, mapped (as device memory) at BOOT_HHDM_BASE + base, for
 * the kernel to print to from its first instruction.  (arm64; on amd64
 * the console is always COM1.)
 */
struct boot_serial {
	uint64_t base;          /* 0 if there is none */
	uint32_t type;          /* BOOT_SERIAL_* */
	uint32_t irq;           /* its interrupt line (a GIC id) */
};

#define BOOT_SERIAL_NONE  0
#define BOOT_SERIAL_PL011 1     /* ARM's PL011 */

struct bootinfo {
	uint64_t magic;
	uint32_t version;
	uint32_t mem_count;     /* entries in mem_map */
	uint64_t mem_map;       /* struct boot_mem_range[mem_count] */

	/*
	 * Regions inside RECLAIMABLE memory that the kernel must keep.
	 * (The bootinfo block itself is one of them.)
	 */
	uint64_t kernel_phys, kernel_size;
	uint64_t initrd_phys, initrd_size;
	uint64_t bootinfo_phys, bootinfo_size;

	uint64_t acpi_rsdp;     /* 0 if the firmware provided none */
	struct boot_framebuffer fb;
	int64_t boot_time;      /* seconds since 1970 (UTC) when loaded, 0 if unknown */
	struct boot_serial serial;
	/*
	 * The partition the loader was loaded from: its GPT unique GUID, as
	 * stored on disk (zero if not known, or not on a GPT disk).
	 */
	uint8_t boot_part[16];
	/*
	 * The root file system's device, as \inix\loader.conf's root=
	 * names it ("blk/sd0p2", "LABEL=root", "UUID=..."): for init to
	 * mount; empty for the boot disk's second partition.
	 */
	char root[64];
};

#endif
