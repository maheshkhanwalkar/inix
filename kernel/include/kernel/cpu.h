/* Per-CPU state. */
#ifndef KERNEL_CPU_H
#define KERNEL_CPU_H

#include <kernel/types.h>
#include <arch/percpu.h>

#ifdef CONFIG_SMP
#define MAX_CPUS CONFIG_MAX_CPUS
#else
#define MAX_CPUS 1
#endif

struct thread;

struct cpu {
	/* The first fields are used from assembly; see CPU_* below. */
	struct cpu *self;
	uint64_t scratch;           /* syscall entry: user stack pointer */
	uint64_t kernel_stack;      /* top of the running thread's kernel stack */

	unsigned id;                /* logical CPU number, 0 = boot CPU */
	bool online;

	struct arch_cpu arch;
};

/* Offsets used by assembly code. */
#define CPU_SCRATCH      8
#define CPU_KERNEL_STACK 16

extern struct cpu cpus[MAX_CPUS];
extern unsigned cpu_count;

static inline struct cpu *this_cpu(void)
{
	return arch_this_cpu();
}

#endif
