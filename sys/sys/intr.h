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

/*
 * Route a device's line: a legacy ISA IRQ on amd64 (e.g. 1 for the PS/2
 * keyboard), edge-triggered, or a GIC line on arm64, level-triggered.
 */
int intr_establish_isa(int irq, intr_fn fn, void *arg);

/* Allocate a message signalled interrupt; returns the message to program. */
int intr_establish_msi(intr_fn fn, void *arg, uint64_t *addr, uint32_t *data);

void intr_disestablish(int intr);

/*
 * A level-triggered line stays raised until the driver has served its
 * device, which in a user space driver is long after the handler: so
 * the handler masks it (intr_mask_level, false for an edge, which is
 * left alone) and the line is unmasked once the driver is done.
 */
bool intr_mask_level(int intr);
void intr_unmask(int intr);

#endif
