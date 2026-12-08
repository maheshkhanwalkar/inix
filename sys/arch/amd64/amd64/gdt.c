/*
 * Global descriptor table and task state segment.
 *
 * In long mode segmentation is mostly gone, but we still need code/data
 * descriptors for the privilege levels and a TSS per CPU, which tells the
 * CPU which stack to use when an interrupt arrives from user mode (rsp0)
 * and provides known-good stacks for double faults and NMIs (IST).
 */
#include <stddef.h>
#include <sys/cpu.h>
#include <lib/libkern/libkern.h>
#include <machine/cpufunc.h>
#include <machine/segments.h>

/* Flat 64-bit code/data descriptors (base and limit are ignored). */
#define SEG_KERNEL_CODE 0x00af9a000000ffffull
#define SEG_KERNEL_DATA 0x00cf92000000ffffull
#define SEG_USER_DATA   0x00cff2000000ffffull
#define SEG_USER_CODE   0x00affa000000ffffull

struct descriptor_ptr {
	uint16_t limit;
	uint64_t base;
} __packed;

void gdt_init_cpu(struct cpu *cpu)
{
	struct arch_cpu *a = &cpu->arch;
	uint64_t tss = (uint64_t)&a->tss;
	uint64_t limit = sizeof(a->tss) - 1;

	a->gdt[0] = 0;
	a->gdt[GDT_KERNEL_CODE / 8] = SEG_KERNEL_CODE;
	a->gdt[GDT_KERNEL_DATA / 8] = SEG_KERNEL_DATA;
	a->gdt[GDT_USER_DATA / 8] = SEG_USER_DATA;
	a->gdt[GDT_USER_CODE / 8] = SEG_USER_CODE;
	/* 64-bit available TSS: a 16 byte system descriptor. */
	a->gdt[GDT_TSS / 8] = (limit & 0xffff) | ((tss & 0xffffff) << 16) |
			      (0x89ull << 40) | (((limit >> 16) & 0xf) << 48) |
			      (((tss >> 24) & 0xff) << 56);
	a->gdt[GDT_TSS / 8 + 1] = tss >> 32;

	/* The I/O permission bitmap denies every port until iomap_load(). */
	a->tss.iomap_base = offsetof(struct tss, iomap);
	memset(a->tss.iomap, 0xff, sizeof(a->tss.iomap));
	for (int i = 0; i < 3; i++)
		a->tss.ist[i] = (uint64_t)a->ist_stacks[i] + IST_STACK_SIZE;

	struct descriptor_ptr gdtr = { sizeof(a->gdt) - 1, (uint64_t)a->gdt };
	__asm__ volatile(
		"lgdt %0\n\t"
		/* Reload CS with a far return, then the data segments. */
		"pushq %1\n\t"
		"leaq 1f(%%rip), %%rax\n\t"
		"pushq %%rax\n\t"
		"lretq\n"
		"1:\n\t"
		"movl %2, %%eax\n\t"
		"movl %%eax, %%ds\n\t"
		"movl %%eax, %%es\n\t"
		"movl %%eax, %%ss\n\t"
		"xorl %%eax, %%eax\n\t"
		"movl %%eax, %%fs\n\t"
		"movl %%eax, %%gs\n\t"
		"ltr %w3"
		: : "m"(gdtr), "i"(GDT_KERNEL_CODE), "i"(GDT_KERNEL_DATA), "r"(GDT_TSS)
		: "rax", "memory");

	/* Loading %gs cleared the base; now point it at this CPU. */
	cpu->self = cpu;
	wrmsr(MSR_GS_BASE, (uint64_t)cpu);
	wrmsr(MSR_KERNEL_GS_BASE, 0);
}
