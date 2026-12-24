/* Signals inside the kernel (see kern_sig.c). */
#ifndef _SYS_SIGNALVAR_H_
#define _SYS_SIGNALVAR_H_

#include <sys/signal.h>

struct proc;
struct thread;
struct trap_frame;

/* What is kept about a pending signal, for its siginfo_t. */
struct ksiginfo {
	int code;               /* si_code */
	int pid;                /* the sender (SI_USER, SI_TKILL) */
	uint32_t uid;
	uintptr_t addr;         /* the faulting address */
	int timer;              /* SI_TIMER: the timer, */
	int overrun;            /* its expiries since this was sent, */
	uint64_t value;         /* and its sigev_value */
};

/* Send sig to p from the kernel (permission is the caller's business). */
void psignal(struct proc *p, int sig);

/* The same, to p's thread td if not NULL, with what its siginfo_t will say. */
void ksignal(struct proc *p, struct thread *td, int sig, const struct ksiginfo *ki);

/* What is kept about sig if it is pending for td (or for p, td NULL), or NULL. */
struct ksiginfo *sigpending_info(struct proc *p, struct thread *td, int sig);

/*
 * A fault in td raised sig: it becomes pending for td if td catches it,
 * otherwise the process is terminated.  Returns whether it is caught.
 */
bool trapsignal(struct thread *td, int sig, int code, uintptr_t addr);

/* Take a pending signal, if any, on the way to user mode (userret). */
void postsig(void);

/* Stop a process (as SIGSTOP would): its threads wait in userret. */
void proc_stop(struct proc *p, int sig);

/*
 * Machine dependent: make the current thread td run the handler of sig
 * when it returns to user mode, saving its registers and 'mask' on its
 * user stack (or its alternate stack, see sigaltstack) with 'info';
 * and undo that from the frame of a sigreturn call.  Both return 0 or
 * -EFAULT.
 */
int cpu_sendsig(struct thread *td, int sig, const struct sigaction *sa, sigset_t mask,
		const siginfo_t *info);
int cpu_sigreturn(struct trap_frame *f, sigset_t *mask);
/* Is sp on td's alternate signal stack? */
bool on_altstack(const struct thread *td, uintptr_t sp);

#endif
