/* x86_64 part of the per-CPU data, reached through the GS segment base. */
#ifndef _MACHINE_CPU_H_
#define _MACHINE_CPU_H_

#include <machine/segments.h>

struct arch_cpu {
	uint64_t gdt[GDT_ENTRIES];
	struct tss tss;
	uint32_t apic_id;
	uint64_t fsbase;            /* value in MSR_FS_BASE (see cpu_switch) */
	uint64_t iomap_gen;         /* whose I/O bitmap the TSS has (see iomap.c) */
	unsigned iomap_lo, iomap_hi; /* its bytes that may allow ports */
	uint8_t ist_stacks[3][IST_STACK_SIZE] __aligned(16);
};

struct cpu;
struct proc;

/* iomap.c */
void iomap_load(struct cpu *c, struct proc *p);
bool iomap_fault(struct proc *p);

/* GS points at the current CPU's struct cpu, whose first field is 'self'. */
static inline struct cpu *arch_this_cpu(void)
{
	struct cpu *c;
	__asm__ volatile("mov %%gs:0, %0" : "=r"(c));
	return c;
}

#endif
