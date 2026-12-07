/* Physical <-> virtual address helpers. */
#ifndef KERNEL_MM_H
#define KERNEL_MM_H

#include <kernel/types.h>
#include <arch/memlayout.h>

extern char __kernel_start[], __text_end[], __rodata_end[], __kernel_end[];
extern paddr_t kernel_phys_base;

/* All RAM is mapped at HHDM_BASE. */
static inline void *phys_to_virt(paddr_t pa)
{
	return (void *)(pa + HHDM_BASE);
}

/* Works for direct-map addresses and for the kernel image. */
static inline paddr_t virt_to_phys(const void *va)
{
	vaddr_t v = (vaddr_t)va;
	if (v >= KERNEL_VBASE)
		return v - KERNEL_VBASE + kernel_phys_base;
	return v - HHDM_BASE;
}

#endif
