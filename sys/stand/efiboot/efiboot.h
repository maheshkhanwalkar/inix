/* Internal interfaces of the UEFI loader. */
#ifndef _STAND_EFIBOOT_EFIBOOT_H_
#define _STAND_EFIBOOT_EFIBOOT_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PAGE_SIZE 4096ull
#define PAGES(n)  (((n) + PAGE_SIZE - 1) / PAGE_SIZE)

void log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void fatal(const char *msg, uint64_t status) __attribute__((noreturn));
void *alloc_pages(uint64_t count, uint64_t *phys);

/* lib/string.c */
void *memcpy(void *dst, const void *src, size_t n);
void *memset(void *dst, int c, size_t n);
int memcmp(const void *a, const void *b, size_t n);

/* The firmware's memory map: its i'th descriptor, and whether that is RAM. */
struct efi_memory_descriptor;
#define EFI_DESC(map, i, dsz) \
	((struct efi_memory_descriptor *)((uint8_t *)(map) + (i) * (dsz)))
bool efi_is_ram(uint32_t efi_type);

/*
 * Architecture hooks.  arch_prepare_paging() runs while boot services are
 * still available and builds the kernel's initial page tables, from the
 * memory map (count descriptors of dsz bytes), with the bootinfo filled in
 * as far as the kernel's place, the initrd and ACPI; it may add what the
 * machine needs (bi->serial).  arch_enter_kernel() runs after
 * ExitBootServices and never returns.
 */
struct bootinfo;
void arch_prepare_paging(struct bootinfo *bi, uint64_t kernel_virt,
			 const struct efi_memory_descriptor *map, uint64_t count, uint64_t dsz);
void arch_enter_kernel(uint64_t entry, uint64_t bootinfo_phys) __attribute__((noreturn));

#endif
