/* Signal delivery on arm64 (see kern_sig.c and <machine/signal.h>). */
#include <sys/core.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/signalvar.h>
#include <sys/systm.h>
#include <vm/vm_map.h>
#include <machine/armreg.h>
#include <machine/frame.h>
#include <machine/signal.h>
#include <machine/vmparam.h>
#include <lib/libkern/libkern.h>

/*
 * The handler gets a struct sigframe below the interrupted stack, or at
 * the top of the alternate stack if it asks for it (SA_ONSTACK) and is
 * not on it already, 16-byte aligned.  The FP/SIMD registers go in the
 * context too: the thread's are still in the registers, which the
 * kernel never uses.
 */
int cpu_sendsig(struct thread *td, int sig, const struct sigaction *sa, sigset_t mask,
		const siginfo_t *info)
{
	static struct sigframe fr;              /* (kernel lock) */
	static struct fpstate fp;
	struct trap_frame *f = td->td_frame;
	bool onstack = on_altstack(td, f->sp);
	uint64_t top = f->sp;

	if ((sa->sa_flags & SA_ONSTACK) && td->td_altstack && !onstack)
		top = td->td_altstack + td->td_altstack_size;
	uint64_t sp = (top - sizeof(fr)) & ~15ul;

	memset(&fr, 0, sizeof(fr));
	fr.sf_info = *info;
	fr.sf_uc.uc_stack = (stack_t){ (void *)td->td_altstack,
				       !td->td_altstack ? SS_DISABLE : onstack ? SS_ONSTACK : 0,
				       td->td_altstack_size };
	fr.sf_uc.uc_sigmask = mask;
	struct sigcontext *sc = &fr.sf_uc.uc_mcontext;
	memcpy(sc->regs, f->x, sizeof(sc->regs));
	sc->sp = f->sp;
	sc->pc = f->elr;
	sc->pstate = f->spsr;
	sc->fault_address = info->si_signo == SIGSEGV || info->si_signo == SIGBUS ?
			    (uint64_t)info->si_addr : 0;
	fpu_save(&fp);
	struct fpsimd_context *fc = (struct fpsimd_context *)sc->reserved;
	fc->magic = FPSIMD_MAGIC;
	fc->size = sizeof(*fc);
	fc->fpsr = fp.fpsr;
	fc->fpcr = fp.fpcr;
	memcpy(fc->vregs, fp.q, sizeof(fc->vregs));     /* (a record of zeros follows) */

	if (sp < USER_BASE || top > USER_TOP || copyout(&fr, (void *)sp, sizeof(fr)))
		return -EFAULT;

	f->elr = (uint64_t)sa->sa_handler;
	f->sp = sp;
	f->x[0] = sig;
	f->x[1] = sp + offsetof(struct sigframe, sf_info);
	f->x[2] = sp + offsetof(struct sigframe, sf_uc);
	f->x[29] = 0;
	f->x[30] = (uint64_t)sa->sa_restorer;
	return 0;
}

/*
 * sigreturn: the handler has returned into the restorer, with the stack
 * pointer where it was given it, at the struct sigframe.  Only what user
 * mode could have set itself is taken back (not the processor state's
 * mode or masks), and not a pc or stack outside user space.  Without the
 * FP/SIMD record, those registers start afresh.
 */
int cpu_sigreturn(struct trap_frame *f, sigset_t *mask)
{
	static struct ucontext uc;              /* (kernel lock) */
	static struct fpstate fp;

	if (copyin((void *)(f->sp + offsetof(struct sigframe, sf_uc)), &uc, sizeof(uc)))
		return -EFAULT;
	const struct sigcontext *sc = &uc.uc_mcontext;
	if (sc->pc >= USER_TOP || sc->sp >= USER_TOP)
		return -EFAULT;
	const struct fpsimd_context *fc = (const void *)sc->reserved;
	memset(&fp, 0, sizeof(fp));
	if (fc->magic == FPSIMD_MAGIC && fc->size == sizeof(*fc)) {
		memcpy(fp.q, fc->vregs, sizeof(fp.q));
		fp.fpsr = fc->fpsr;
		fp.fpcr = fc->fpcr;
	}
	fpu_load(&fp);

	memcpy(f->x, sc->regs, sizeof(f->x));
	f->sp = sc->sp;
	f->elr = sc->pc;
	f->spsr = (f->spsr & ~PSR_NZCV) | (sc->pstate & PSR_NZCV);
	*mask = uc.uc_sigmask;
	return 0;
}

/*
 * A thread's registers for its core (<sys/core.h>): x0 - x30, sp, pc and
 * pstate, then its FP/SIMD registers, which a thread not running has
 * saved (cpu_switch), as Linux's struct user_fpsimd_state.
 */
void cpu_core_thread(struct thread *td, struct core_thread *ct)
{
	const struct trap_frame *f = td->td_frame;

	_Static_assert(31 + 3 <= CORE_NREGS, "core regs");
	_Static_assert(sizeof(td->td_md.md_fpu) <= CORE_FPSIZE, "core fp");
	memcpy(ct->regs, f->x, sizeof(f->x));
	ct->regs[31] = f->sp;
	ct->regs[32] = f->elr;
	ct->regs[33] = f->spsr;
	ct->nregs = 34;
	memcpy(ct->fp, &td->td_md.md_fpu, sizeof(td->td_md.md_fpu));
	ct->fpsize = sizeof(td->td_md.md_fpu);
	ct->tls = td->td_md.md_tpidr;
}
