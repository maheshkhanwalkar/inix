/*
 * The interface every architecture port implements.  Core kernel code only
 * talks to the hardware through these functions (and the inline helpers in
 * <arch/...> headers that they reference).
 */
#ifndef _SYS_MACHDEP_H_
#define _SYS_MACHDEP_H_

#include <sys/types.h>

/* Bring up the boot CPU far enough for printf and exception handling. */
void arch_early_init(void);

/* Discover CPUs and interrupt controllers, start the clock. */
void cpu_startup(void);

/* Stop this CPU for good (interrupts disabled). */
void arch_halt(void) __dead;

/* Print a stack trace of the current kernel stack. */
void arch_backtrace(void);

#endif
