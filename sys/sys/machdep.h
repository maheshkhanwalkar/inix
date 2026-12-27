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

struct cpu;
struct thread;

/* Prepare a new thread's kernel stack (vm_machdep.c). */
void cpu_thread_init(struct thread *td);
/* Set the user mode registers a new thread starts with. */
void cpu_thread_set_user(struct thread *td, uintptr_t entry, uintptr_t stack,
			 uintptr_t arg0, uintptr_t arg1);
/* The same, as a copy of the current thread's (FPU and TLS too), on another stack, returning 0. */
void cpu_thread_clone(struct thread *td, uintptr_t stack);
/*
 * exec: the current thread starts anew at entry, as cpu_thread_set_user
 * sets a new one up, with FPU state and TLS pointer reset.  The system
 * call then returns frame_retval(), which is arg0.
 */
void cpu_thread_exec(struct thread *td, uintptr_t entry, uintptr_t stack,
		     uintptr_t arg0, uintptr_t arg1);
/* Enable interrupts and wait for one, atomically; returns with them disabled. */
void cpu_idle(void);
/* Set the thread pointer (TLS base) of a user thread. */
void cpu_set_tls(struct thread *td, uintptr_t base);
/* Let p use I/O ports [base, base + count); -EINVAL where there are none. */
struct proc;
int cpu_ioport_enable(struct proc *p, uint64_t base, uint64_t count);
/* Free the machine dependent state of a process. */
void cpu_proc_free(struct proc *p);
/* Switch from 'old' (the current thread) to 'new'. */
void cpu_switch(struct thread *old, struct thread *new);
/* Called while spinning for the kernel lock. */
void cpu_lock_spin_hook(void);
/* Ask another CPU to reschedule / to flush its TLB (see pmap_update). */
void cpu_send_resched(struct cpu *c);
void cpu_send_tlb_shootdown(struct cpu *c);

/* Start the other processors; they idle until there is work. */
void cpu_boot_secondary_processors(void);

/* Stop all other CPUs (used by panic). */
void cpu_halt_others(void);

/* Restart, halt or power off (RB_*, <sys/reboot.h>); only other CPUs stopped. */
void cpu_reboot(unsigned how) __dead;

/* Stop this CPU for good (interrupts disabled). */
void arch_halt(void) __dead;

/* Print a stack trace of the current kernel stack. */
void arch_backtrace(void);

/*
 * 64 random bits from a hardware generator, if the CPU has one.
 * Returns false if it has none (or it failed).
 */
bool cpu_random(uint64_t *v);

/* A fast counter for mixing into weak randomness (a cycle counter). */
uint64_t cpu_counter(void);

/* Fill in the machine's devices that init hands out (the serial console, PCI). */
struct sys_bootinfo;
void cpu_bootinfo(struct sys_bootinfo *b);

#endif
