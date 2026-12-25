/* AArch64 instruction wrappers used by machine independent code. */
#ifndef _MACHINE_CPUFUNC_H_
#define _MACHINE_CPUFUNC_H_

#include <sys/types.h>
#include <machine/armreg.h>

static inline void cpu_relax(void) { __asm__ volatile("yield" ::: "memory"); }

/* Mask (and unmask) IRQs and FIQs: the kernel runs with them masked. */
static inline void intr_disable(void) { __asm__ volatile("msr daifset, #3" ::: "memory"); }
static inline void intr_enable(void) { __asm__ volatile("msr daifclr, #3" ::: "memory"); }

/* Save and disable / restore the interrupt mask. */
static inline unsigned long irq_save(void)
{
	unsigned long f = READ_SPECIALREG(daif);
	intr_disable();
	return f;
}

static inline void irq_restore(unsigned long flags)
{
	WRITE_SPECIALREG(daif, flags);
}

/* The virtual counter (the generic timer's), in order with what came before. */
static inline uint64_t cntvct(void)
{
	isb();
	return READ_SPECIALREG(cntvct_el0);
}

void arch_cpu_setup(void);

#endif
