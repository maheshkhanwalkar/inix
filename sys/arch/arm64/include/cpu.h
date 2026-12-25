/* arm64 part of the per-CPU data, reached through TPIDR_EL1. */
#ifndef _MACHINE_CPU_H_
#define _MACHINE_CPU_H_

#include <sys/types.h>

struct arch_cpu {
	uint64_t mpidr;             /* its affinity (MPIDR_EL1), as PSCI and ACPI name it */
	uint32_t gic_mask;          /* its bit in the GIC's target lists */
};

struct cpu;

/* TPIDR_EL1 points at the current CPU's struct cpu. */
static inline struct cpu *arch_this_cpu(void)
{
	struct cpu *c;
	__asm__ volatile("mrs %0, tpidr_el1" : "=r"(c));
	return c;
}

#endif
