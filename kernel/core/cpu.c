/* Generic per-CPU bookkeeping. */
#include <kernel/cpu.h>

struct cpu cpus[MAX_CPUS];
unsigned cpu_count = 1;

_Static_assert(offsetof(struct cpu, scratch) == CPU_SCRATCH, "asm offset");
_Static_assert(offsetof(struct cpu, kernel_stack) == CPU_KERNEL_STACK, "asm offset");
