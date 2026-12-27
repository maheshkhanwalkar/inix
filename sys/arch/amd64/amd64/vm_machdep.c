/* amd64 thread setup and switching. */
#include <sys/cpu.h>
#include <sys/machdep.h>
#include <sys/proc.h>
#include <vm/pmap.h>
#include <machine/cpufunc.h>
#include <machine/frame.h>
#include <machine/intr.h>
#include <machine/pmap.h>
#include <sys/systm.h>
#include <machine/segments.h>
#include <lib/libkern/libkern.h>

void cpu_switchto(uint64_t *old_rsp, uint64_t new_rsp);
void thread_trampoline(void);

/* Default FPU state: all exceptions masked (FCW 0x37f, MXCSR 0x1f80). */
static void fpu_default(struct thread *td)
{
	memset(td->td_md.md_fpu, 0, sizeof(td->td_md.md_fpu));
	*(uint16_t *)&td->td_md.md_fpu[0] = 0x37f;
	*(uint32_t *)&td->td_md.md_fpu[24] = 0x1f80;
}

/*
 * Build the stack of a new thread so that the first cpu_switchto() to it
 * "returns" into thread_trampoline with the stack pointer at td_frame.
 */
void cpu_thread_init(struct thread *td)
{
	uint64_t *sp = (uint64_t *)td->td_frame;

	*--sp = (uint64_t)thread_trampoline;    /* return address */
	for (int i = 0; i < 6; i++)
		*--sp = 0;                       /* rbp rbx r12-r15 */
	td->td_md.md_rsp = (uint64_t)sp;
	fpu_default(td);
}

void cpu_thread_set_user(struct thread *td, uintptr_t entry, uintptr_t stack,
			 uintptr_t arg0, uintptr_t arg1)
{
	struct trap_frame *f = td->td_frame;

	memset(f, 0, sizeof(*f));
	f->rip = entry;
	f->cs = GDT_USER_CODE | 3;
	f->rflags = RFLAGS_IF | 0x2;
	f->rsp = stack;
	f->ss = GDT_USER_DATA | 3;
	f->rdi = arg0;
	f->rsi = arg1;
	/* IOPL stays 0: I/O ports go by the TSS bitmap (iomap.c). */
}

void cpu_thread_exec(struct thread *td, uintptr_t entry, uintptr_t stack,
		     uintptr_t arg0, uintptr_t arg1)
{
	cpu_thread_set_user(td, entry, stack, arg0, arg1);
	td->td_frame->vector = VEC_FULL_RETURN;         /* iretq: sysret takes rip from rcx */
	fpu_default(td);
	__asm__ volatile("fxrstor64 %0" : : "m"(td->td_md.md_fpu));
	cpu_set_tls(td, 0);
}

void cpu_thread_clone(struct thread *td, uintptr_t stack)
{
	struct thread *self = curthread;
	struct trap_frame *f = td->td_frame;

	*f = *self->td_frame;
	f->rax = 0;
	f->rsp = stack;
	f->vector = VEC_FULL_RETURN;    /* every register, as the caller had them */
	__asm__ volatile("fxsave64 %0" : "=m"(td->td_md.md_fpu));
	td->td_md.md_fsbase = self->td_md.md_fsbase;
}

void cpu_idle(void)
{
	/* sti takes effect after the next instruction, so nothing slips in. */
	__asm__ volatile("sti; hlt; cli" ::: "memory");
}

void cpu_set_tls(struct thread *td, uintptr_t base)
{
	td->td_md.md_fsbase = base;
	if (td == curthread) {
		wrmsr(MSR_FS_BASE, base);
		this_cpu()->arch.fsbase = base;
	}
}

static inline bool is_user(struct thread *td)
{
	return td->td_proc != &proc0;
}

void cpu_switch(struct thread *old, struct thread *new)
{
	struct cpu *c = this_cpu();

	/* User FPU/SSE state (the kernel itself never touches those registers). */
	if (is_user(old))
		__asm__ volatile("fxsave64 %0" : "=m"(old->td_md.md_fpu));
	if (is_user(new)) {
		__asm__ volatile("fxrstor64 %0" : : "m"(new->td_md.md_fpu));
		/*
		 * User code cannot change the FS base itself (CR4.FSGSBASE is
		 * off), so md_fsbase is always current; MSR writes are slow,
		 * so skip the common case of an unchanged value.
		 */
		if (c->arch.fsbase != new->td_md.md_fsbase) {
			wrmsr(MSR_FS_BASE, new->td_md.md_fsbase);
			c->arch.fsbase = new->td_md.md_fsbase;
		}
		iomap_load(c, new->td_proc);
	}

	/* Kernel entries from user mode land on the new thread's stack. */
	uint64_t top = (uint64_t)new->td_kstack + KSTACK_SIZE;
	c->kernel_stack = top;
	c->arch.tss.rsp[0] = top;

	pmap_activate(new->td_proc->p_pmap);
	cpu_switchto(&old->td_md.md_rsp, new->td_md.md_rsp);
}

void cpu_send_resched(struct cpu *c)
{
	lapic_send_ipi(c->arch.apic_id, VEC_IPI_RESCHED);
}

void cpu_send_tlb_shootdown(struct cpu *c)
{
	lapic_send_ipi(c->arch.apic_id, VEC_IPI_TLB);
}

/* While waiting for the kernel lock: honour panics and TLB shootdowns. */
void cpu_lock_spin_hook(void)
{
	if (panicking)
		arch_halt();
	pmap_tlb_poll();
}
