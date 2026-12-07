/* x86_64 part of the per-CPU data, reached through the GS segment base. */
#ifndef _MACHINE_CPU_H_
#define _MACHINE_CPU_H_

#include <machine/segments.h>

struct arch_cpu {
	uint64_t gdt[GDT_ENTRIES];
	struct tss tss;
	uint32_t apic_id;
	uint64_t fsbase;            /* value in MSR_FS_BASE (see cpu_switch) */
	uint8_t ist_stacks[3][IST_STACK_SIZE] __aligned(16);
};

struct cpu;

/* GS points at the current CPU's struct cpu, whose first field is 'self'. */
static inline struct cpu *arch_this_cpu(void)
{
	struct cpu *c;
	__asm__ volatile("mov %%gs:0, %0" : "=r"(c));
	return c;
}

#endif
