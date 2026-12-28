/* Signal delivery on amd64 (see kern_sig.c and <machine/signal.h>). */
#include <sys/core.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/signalvar.h>
#include <sys/systm.h>
#include <vm/vm_map.h>
#include <machine/frame.h>
#include <machine/signal.h>
#include <machine/vmparam.h>
#include <lib/libkern/libkern.h>

/* The flags user code may change: the arithmetic ones, TF, DF and AC. */
#define USER_RFLAGS 0x40dd5ul
#define RFLAGS_DF   0x400ul

/* The MXCSR bits FXRSTOR accepts (from FXSAVE's MXCSR_MASK). */
static uint32_t mxcsr_mask(void)
{
	static uint8_t img[FPSTATE_SIZE] __attribute__((aligned(16)));  /* (kernel lock) */
	static uint32_t mask;

	if (!mask) {
		__asm__ volatile("fxsave64 %0" : "=m"(img));
		mask = *(uint32_t *)(img + 28);
		if (!mask)
			mask = 0xffbf;
	}
	return mask;
}

/*
 * The handler gets a struct sigframe below the interrupted stack (past
 * the 128-byte red zone), or at the top of the alternate stack if the
 * handler asks for it (SA_ONSTACK) and is not on it already, with the
 * FXSAVE image above it.  sf_ret sits where a call would have put the
 * return address, so the stack is aligned as the ABI wants at a
 * function's entry.  The user FPU state is still in the registers: the
 * kernel never uses them.
 */
int cpu_sendsig(struct thread *td, int sig, const struct sigaction *sa, sigset_t mask,
		const siginfo_t *info)
{
	static struct sigframe fr;              /* (kernel lock) */
	static uint8_t fpu[FPSTATE_SIZE] __attribute__((aligned(16)));
	struct trap_frame *f = td->td_frame;
	bool onstack = on_altstack(td, f->rsp);
	uint64_t top = f->rsp - 128;

	if ((sa->sa_flags & SA_ONSTACK) && td->td_altstack && !onstack)
		top = td->td_altstack + td->td_altstack_size;
	uint64_t fpstate = (top - FPSTATE_SIZE) & ~15ul;
	uint64_t sp = ((fpstate - sizeof(fr)) & ~15ul) - 8;

	memset(&fr, 0, sizeof(fr));
	fr.sf_ret = (uint64_t)sa->sa_restorer;
	fr.sf_info = *info;
	fr.sf_uc.uc_stack = (stack_t){ (void *)td->td_altstack,
				       !td->td_altstack ? SS_DISABLE : onstack ? SS_ONSTACK : 0,
				       td->td_altstack_size };
	fr.sf_uc.uc_sigmask = mask;
	struct sigcontext *sc = &fr.sf_uc.uc_mcontext;
	*sc = (struct sigcontext){
		.r8 = f->r8, .r9 = f->r9, .r10 = f->r10, .r11 = f->r11,
		.r12 = f->r12, .r13 = f->r13, .r14 = f->r14, .r15 = f->r15,
		.rdi = f->rdi, .rsi = f->rsi, .rbp = f->rbp, .rbx = f->rbx,
		.rdx = f->rdx, .rax = f->rax, .rcx = f->rcx, .rsp = f->rsp,
		.rip = f->rip, .rflags = f->rflags, .cs = f->cs, .ss = f->ss,
		.err = f->error, .trapno = f->vector < VEC_IRQ_BASE ? f->vector : 0,
		.oldmask = mask, .cr2 = info->si_signo == SIGSEGV ? (uint64_t)info->si_addr : 0,
		.fpstate = fpstate,
	};
	__asm__ volatile("fxsave64 %0" : "=m"(fpu));
	if (sp < USER_BASE || top > USER_TOP || copyout(fpu, (void *)fpstate, sizeof(fpu)) ||
	    copyout(&fr, (void *)sp, sizeof(fr)))
		return -EFAULT;

	f->rip = (uint64_t)sa->sa_handler;
	f->rsp = sp;
	f->rdi = sig;
	f->rsi = sp + offsetof(struct sigframe, sf_info);
	f->rdx = sp + offsetof(struct sigframe, sf_uc);
	f->rax = 0;
	f->rflags &= ~RFLAGS_DF;                /* the ABI wants it clear */
	f->vector = VEC_FULL_RETURN;
	return 0;
}

/*
 * sigreturn: the handler has returned into the restorer, which popped
 * sf_ret, so the stack pointer is 8 bytes into the struct sigframe.
 * Only what user mode could have set itself is taken back: not the
 * segments, not the privileged flags, and nothing that would make the
 * return to user mode fault in the kernel (a non-canonical rip, MXCSR
 * reserved bits).  With no FXSAVE image, the FPU starts afresh.
 */
int cpu_sigreturn(struct trap_frame *f, sigset_t *mask)
{
	static struct ucontext uc;              /* (kernel lock) */
	static uint8_t fpu[FPSTATE_SIZE] __attribute__((aligned(16)));

	uint64_t frame = f->rsp - sizeof(uint64_t);
	if (copyin((void *)(frame + offsetof(struct sigframe, sf_uc)), &uc, sizeof(uc)))
		return -EFAULT;
	const struct sigcontext *sc = &uc.uc_mcontext;
	if (sc->rip >= USER_TOP || sc->rsp >= USER_TOP)
		return -EFAULT;
	if (sc->fpstate) {
		if (copyin((void *)sc->fpstate, fpu, sizeof(fpu)))
			return -EFAULT;
		*(uint32_t *)(fpu + 24) &= mxcsr_mask();
		__asm__ volatile("fxrstor64 %0" : : "m"(fpu));
	} else {
		uint32_t mxcsr = 0x1f80;
		__asm__ volatile("fninit; ldmxcsr %0" : : "m"(mxcsr));
	}

	f->r8 = sc->r8; f->r9 = sc->r9; f->r10 = sc->r10; f->r11 = sc->r11;
	f->r12 = sc->r12; f->r13 = sc->r13; f->r14 = sc->r14; f->r15 = sc->r15;
	f->rdi = sc->rdi; f->rsi = sc->rsi; f->rbp = sc->rbp; f->rbx = sc->rbx;
	f->rdx = sc->rdx; f->rax = sc->rax; f->rcx = sc->rcx; f->rsp = sc->rsp;
	f->rip = sc->rip;
	f->rflags = (f->rflags & ~USER_RFLAGS) | (sc->rflags & USER_RFLAGS);
	f->vector = VEC_FULL_RETURN;    /* every register back: iretq, not sysret */
	f->error = 0;
	*mask = uc.uc_sigmask;
	return 0;
}

/*
 * A thread's registers for its core (<sys/core.h>): Linux's struct
 * user_regs_struct and its FXSAVE image, which a thread not running has
 * saved (cpu_switch).
 */
void cpu_core_thread(struct thread *td, struct core_thread *ct)
{
	const struct trap_frame *f = td->td_frame;
	uint64_t regs[] = {
		f->r15, f->r14, f->r13, f->r12, f->rbp, f->rbx, f->r11, f->r10,
		f->r9, f->r8, f->rax, f->rcx, f->rdx, f->rsi, f->rdi,
		f->vector == VEC_SYSCALL ? f->rax : ~0ul,      /* orig_rax: the call, if in one */
		f->rip, f->cs, f->rflags, f->rsp, f->ss,
		td->td_md.md_fsbase, 0,                         /* fs_base, gs_base */
		0, 0, 0, 0,                                     /* ds, es, fs, gs */
	};
	_Static_assert(sizeof(regs) / sizeof(regs[0]) <= CORE_NREGS, "core regs");
	_Static_assert(sizeof(td->td_md.md_fpu) <= CORE_FPSIZE, "core fp");
	memcpy(ct->regs, regs, sizeof(regs));
	ct->nregs = sizeof(regs) / sizeof(regs[0]);
	memcpy(ct->fp, td->td_md.md_fpu, sizeof(td->td_md.md_fpu));
	ct->fpsize = sizeof(td->td_md.md_fpu);
	ct->tls = td->td_md.md_fsbase;
}
