/*
 * The interface every architecture port implements.  Core kernel code only
 * talks to the hardware through these functions (and the inline helpers in
 * <arch/...> headers that they reference).
 */
#ifndef KERNEL_ARCH_H
#define KERNEL_ARCH_H

#include <kernel/types.h>

/* Bring up the boot CPU far enough for printk and exception handling. */
void arch_early_init(void);

/* Stop this CPU for good (interrupts disabled). */
void arch_halt(void) __noreturn;

/* Print a stack trace of the current kernel stack. */
void arch_backtrace(void);

#endif
