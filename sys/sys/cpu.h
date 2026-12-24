/* Per-CPU state. */
#ifndef _SYS_CPU_H_
#define _SYS_CPU_H_

#include <sys/queue.h>
#include <sys/types.h>
#include <machine/cpu.h>

#ifdef CONFIG_SMP
#define MAX_CPUS CONFIG_MAX_CPUS
#else
#define MAX_CPUS 1
#endif

struct thread;

/* Run queue: one FIFO per priority plus a bitmap of non-empty ones. */
struct runq {
	TAILQ_HEAD(, thread) rq_queues[32];
	uint32_t rq_bitmap;
	unsigned rq_count;
};

struct cpu {
	/* The first fields are used from assembly; see CPU_* below. */
	struct cpu *self;
	uint64_t scratch;           /* syscall entry: user stack pointer */
	uint64_t kernel_stack;      /* top of the running thread's kernel stack */

	unsigned id;                /* logical CPU number, 0 = boot CPU */
	bool online;

	struct thread *ci_curthread; /* running thread */
	struct thread *idle;        /* this CPU's idle thread */
	struct runq runq;
	bool want_resched;          /* switch at the next opportunity */
	int slice;                  /* clock ticks left in the time slice */
	struct thread *reap;        /* exited thread to free after switching */
	uint64_t switched_at;       /* nanouptime of the last switch (CPU time) */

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
