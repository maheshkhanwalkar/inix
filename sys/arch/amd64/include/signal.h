/*
 * What a signal handler finds on its stack on amd64: Linux's frame, so
 * that siginfo_t, ucontext_t and mcontext_t are where its C libraries
 * look.  The handler is called as handler(sig, siginfo_t *, ucontext_t
 * *) with the address of the C library's restorer as its return
 * address; the restorer calls sigreturn, which takes the context back
 * from the stack, with any change the handler made to it.
 */
#ifndef _MACHINE_SIGNAL_H_
#define _MACHINE_SIGNAL_H_

#include <sys/signal.h>

/* The registers (mcontext_t: gregs[23], fpregs, 8 reserved). */
struct sigcontext {
	uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
	uint64_t rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp;
	uint64_t rip, rflags;
	uint16_t cs, gs, fs, ss;
	uint64_t err, trapno, oldmask, cr2;
	uint64_t fpstate;               /* user address of an FXSAVE image (512 bytes), or 0 */
	uint64_t reserved[8];
};

struct ucontext {
	uint64_t uc_flags;
	uint64_t uc_link;
	stack_t uc_stack;               /* the alternate stack (sigaltstack) */
	struct sigcontext uc_mcontext;
	sigset_t uc_sigmask;            /* the mask to go back to */
};

struct sigframe {
	uint64_t sf_ret;                /* return address: the restorer */
	struct ucontext sf_uc;
	siginfo_t sf_info;
	/* Above it, 16-byte aligned: the FXSAVE image. */
};

#define FPSTATE_SIZE 512

#endif
