/* Signal delivery on amd64 (see kern_sig.c and <machine/signal.h>). */
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/signalvar.h>
#include <sys/systm.h>
#include <vm/vm_map.h>
#include <machine/frame.h>
#include <machine/signal.h>
#include <machine/vmparam.h>

/* The flags user code may change: the arithmetic ones, TF, DF and AC. */
#define USER_RFLAGS 0x40dd5ul
#define RFLAGS_DF   0x400ul

/*
 * The handler gets a struct sigframe below the interrupted stack (past
 * the 128-byte red zone).  sf_ret sits where a call would have put the
 * return address, so the stack is aligned as the ABI wants at a
 * function's entry.  The user FPU state is still in the registers: the
 * kernel never uses them.
 */
int cpu_sendsig(struct thread *td, int sig, const struct sigaction *sa, sigset_t mask)
{
	struct trap_frame *f = td->td_frame;
	struct sigframe fr = { 0 };
	uint64_t sp = ((f->rsp - 128 - sizeof(fr)) & ~15ul) - 8;

	fr.sf_ret = (uint64_t)sa->sa_restorer;
	fr.sf_sc.sc_regs = *f;
	fr.sf_sc.sc_mask = mask;
	__asm__ volatile("fxsave64 %0" : "=m"(fr.sf_sc.sc_fpu));
	if (sp < USER_BASE || sp + sizeof(fr) > USER_TOP || copyout(&fr, (void *)sp, sizeof(fr)))
		return -EFAULT;

	f->rip = (uint64_t)sa->sa_handler;
	f->rsp = sp;
	f->rdi = sig;
	f->rsi = 0;
	f->rdx = sp + offsetof(struct sigframe, sf_sc);
	f->rflags &= ~RFLAGS_DF;                /* the ABI wants it clear */
	f->vector = VEC_FULL_RETURN;
	return 0;
}

/*
 * sigreturn: the handler has returned into the restorer, which popped
 * sf_ret, so the stack pointer is 8 bytes into the struct sigframe.  Only what user mode could have set
 * itself is taken back: not the segments, not the privileged flags, and
 * nothing that would make the return to user mode fault in the kernel
 * (a non-canonical rip, MXCSR reserved bits).
 */
int cpu_sigreturn(struct trap_frame *f, sigset_t *mask)
{
	static struct sigcontext sc;            /* (under the kernel lock) */
	static uint8_t cur[512] __attribute__((aligned(16)));

	uint64_t frame = f->rsp - sizeof(uint64_t);
	if (copyin((void *)(frame + offsetof(struct sigframe, sf_sc)), &sc, sizeof(sc)))
		return -EFAULT;
	struct trap_frame *r = &sc.sc_regs;
	if (r->rip >= USER_TOP || r->rsp >= USER_TOP)
		return -EFAULT;

	__asm__ volatile("fxsave64 %0" : "=m"(cur));
	uint32_t mxcsr_mask = *(uint32_t *)(cur + 28);
	*(uint32_t *)(sc.sc_fpu + 24) &= mxcsr_mask ? mxcsr_mask : 0xffbf;
	__asm__ volatile("fxrstor64 %0" : : "m"(sc.sc_fpu));

	uint64_t rflags = (f->rflags & ~USER_RFLAGS) | (r->rflags & USER_RFLAGS);
	r->cs = f->cs;
	r->ss = f->ss;
	r->rflags = rflags;
	r->vector = VEC_FULL_RETURN;    /* every register back: iretq, not sysret */
	r->error = 0;
	*f = *r;
	*mask = sc.sc_mask;
	return 0;
}
