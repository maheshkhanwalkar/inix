/*
 * Kernel interrupt handlers.
 *
 * In a microkernel almost every device interrupt is forwarded to a user
 * space driver, but the kernel still owns the hardware vectors.  These
 * machine dependent functions hand out vectors and route device
 * interrupts to them; the returned number identifies the interrupt.
 */
#ifndef _SYS_INTR_H_
#define _SYS_INTR_H_

#include <sys/types.h>

typedef void (*intr_fn)(void *arg);

/* Route a legacy ISA IRQ (e.g. 1 for the PS/2 keyboard). */
int intr_establish_isa(int irq, intr_fn fn, void *arg);

/* Allocate a message signalled interrupt; returns the message to program. */
int intr_establish_msi(intr_fn fn, void *arg, uint64_t *addr, uint32_t *data);

void intr_disestablish(int intr);

#endif
