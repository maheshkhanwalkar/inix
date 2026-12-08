/*
 * What a signal handler finds on its stack on amd64.  The handler is
 * called as handler(sig, NULL, struct sigcontext *) with the address of
 * the C library's restorer as its return address; the restorer calls
 * sigreturn, which takes the context back from the stack.
 */
#ifndef _MACHINE_SIGNAL_H_
#define _MACHINE_SIGNAL_H_

#include <sys/signal.h>
#include <machine/frame.h>

struct sigcontext {
	struct trap_frame sc_regs;      /* the interrupted registers */
	sigset_t sc_mask;               /* the signal mask to go back to */
	uint64_t sc_pad;
	uint8_t sc_fpu[512] __attribute__((aligned(16)));  /* FXSAVE image */
};

struct sigframe {
	uint64_t sf_ret;                /* return address: the restorer */
	struct sigcontext sf_sc;        /* 16-byte aligned */
};

#endif
