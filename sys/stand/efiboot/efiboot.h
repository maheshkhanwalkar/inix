/* Internal interfaces of the UEFI loader. */
#ifndef _STAND_EFIBOOT_EFIBOOT_H_
#define _STAND_EFIBOOT_EFIBOOT_H_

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

/*
 * Architecture hooks.  arch_prepare_paging() runs while boot services are
 * still available and builds the kernel's initial page tables;
 * arch_enter_kernel() runs after ExitBootServices and never returns.
 */
void arch_prepare_paging(uint64_t ram_top, uint64_t kernel_virt,
			 uint64_t kernel_phys, uint64_t kernel_size);
void arch_enter_kernel(uint64_t entry, uint64_t bootinfo_phys) __attribute__((noreturn));

#endif
