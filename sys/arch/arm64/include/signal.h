/*
 * What a signal handler finds on its stack on arm64: Linux's frame, so
 * that siginfo_t, ucontext_t and mcontext_t are where its C libraries
 * look.  The handler is called as handler(sig, siginfo_t *, ucontext_t
 * *) with the C library's restorer in the link register; the restorer
 * calls sigreturn, which takes the context back from the stack, with
 * any change the handler made to it.
 */
#ifndef _MACHINE_SIGNAL_H_
#define _MACHINE_SIGNAL_H_

#include <sys/signal.h>

/* The registers (mcontext_t), and the FP/SIMD ones in its reserved space. */
struct sigcontext {
	uint64_t fault_address;
	uint64_t regs[31];
	uint64_t sp, pc, pstate;
	uint8_t reserved[4096] __attribute__((aligned(16)));
};

/* The first record in 'reserved': FP/SIMD, then a record of zeros. */
#define FPSIMD_MAGIC 0x46508001
struct fpsimd_context {
	uint32_t magic, size;
	uint32_t fpsr, fpcr;
	__uint128_t vregs[32];
};

struct ucontext {
	uint64_t uc_flags;
	uint64_t uc_link;
	stack_t uc_stack;               /* the alternate stack (sigaltstack) */
	sigset_t uc_sigmask;            /* the mask to go back to */
	uint8_t uc_sigmask_rest[128 - sizeof(sigset_t)];        /* (Linux's is 1024 bits) */
	struct sigcontext uc_mcontext;
};

struct sigframe {
	siginfo_t sf_info;
	struct ucontext sf_uc;
};

#endif
