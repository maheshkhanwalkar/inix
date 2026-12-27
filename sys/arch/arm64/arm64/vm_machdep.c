/* arm64 thread setup and switching. */
#include <sys/cpu.h>
#include <sys/errno.h>
#include <sys/machdep.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <vm/pmap.h>
#include <machine/armreg.h>
#include <machine/cpufunc.h>
#include <machine/frame.h>
#include <machine/intr.h>
#include <lib/libkern/libkern.h>

void cpu_switchto(uint64_t *old_sp, uint64_t new_sp);
void thread_trampoline(void);

/*
 * Build the stack of a new thread so that the first cpu_switchto() to it
 * "returns" into thread_trampoline with the stack pointer at td_frame.
 */
void cpu_thread_init(struct thread *td)
{
	uint64_t *sp = (uint64_t *)td->td_frame - 12;

	memset(sp, 0, 12 * sizeof(*sp));        /* x29 x30 x19 - x28 */
	sp[1] = (uint64_t)thread_trampoline;    /* x30: where to "return" */
	td->td_md.md_sp = (uint64_t)sp;
	memset(&td->td_md.md_fpu, 0, sizeof(td->td_md.md_fpu));
	td->td_md.md_tpidr = 0;
}

void cpu_thread_set_user(struct thread *td, uintptr_t entry, uintptr_t stack,
			 uintptr_t arg0, uintptr_t arg1)
{
	struct trap_frame *f = td->td_frame;

	memset(f, 0, sizeof(*f));
	f->elr = entry;
	f->spsr = PSR_M_EL0T;           /* interrupts unmasked */
	f->sp = stack;
	f->x[0] = arg0;
	f->x[1] = arg1;
}

void cpu_thread_exec(struct thread *td, uintptr_t entry, uintptr_t stack,
		     uintptr_t arg0, uintptr_t arg1)
{
	cpu_thread_set_user(td, entry, stack, arg0, arg1);
	memset(&td->td_md.md_fpu, 0, sizeof(td->td_md.md_fpu));
	fpu_load(&td->td_md.md_fpu);
	cpu_set_tls(td, 0);
}

void cpu_thread_clone(struct thread *td, uintptr_t stack)
{
	struct trap_frame *f = td->td_frame;

	*f = *curthread->td_frame;
	f->x[0] = 0;
	f->sp = stack;
	fpu_save(&td->td_md.md_fpu);    /* (ours are in the registers) */
	td->td_md.md_tpidr = READ_SPECIALREG(tpidr_el0);
}

/*
 * Wait for an interrupt.  wfi wakes for one that is pending even while
 * masked, so it is unmasked only after: none can slip in between.
 */
void cpu_idle(void)
{
	__asm__ volatile("dsb sy; wfi; msr daifclr, #3; isb; msr daifset, #3" ::: "memory");
}

void cpu_set_tls(struct thread *td, uintptr_t base)
{
	td->td_md.md_tpidr = base;
	if (td == curthread)
		WRITE_SPECIALREG(tpidr_el0, base);
}

int cpu_ioport_enable(struct proc *p, uint64_t base, uint64_t count)
{
	return -EINVAL;                 /* (there are no I/O ports) */
}

void cpu_proc_free(struct proc *p)
{
}

static inline bool is_user(struct thread *td)
{
	return td->td_proc != &proc0;
}

void cpu_switch(struct thread *old, struct thread *new)
{
	/* User FP/SIMD state and thread pointer (user mode may set it itself). */
	if (is_user(old)) {
		fpu_save(&old->td_md.md_fpu);
		old->td_md.md_tpidr = READ_SPECIALREG(tpidr_el0);
	}
	if (is_user(new)) {
		fpu_load(&new->td_md.md_fpu);
		WRITE_SPECIALREG(tpidr_el0, new->td_md.md_tpidr);
	}
	this_cpu()->kernel_stack = (uint64_t)new->td_kstack + KSTACK_SIZE;
	pmap_activate(new->td_proc->p_pmap);
	cpu_switchto(&old->td_md.md_sp, new->td_md.md_sp);
}

void cpu_send_resched(struct cpu *c)
{
	gic_send_sgi(c->arch.gic_mask, IPI_RESCHED);
}

/* (Page table changes are broadcast by the TLB instructions themselves.) */
void cpu_send_tlb_shootdown(struct cpu *c)
{
}

void cpu_halt_others(void)
{
	for (unsigned i = 0; i < cpu_count; i++)
		if (&cpus[i] != this_cpu() && cpus[i].online)
			gic_send_sgi(cpus[i].arch.gic_mask, IPI_HALT);
}

/* While waiting for the kernel lock: honour panics. */
void cpu_lock_spin_hook(void)
{
	if (panicking)
		arch_halt();
}
