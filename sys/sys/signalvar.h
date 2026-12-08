/* Signals inside the kernel (see kern_sig.c). */
#ifndef _SYS_SIGNALVAR_H_
#define _SYS_SIGNALVAR_H_

#include <sys/signal.h>

struct proc;
struct thread;
struct trap_frame;

/* Send sig to p (permission is the caller's business). */
void psignal(struct proc *p, int sig);

/*
 * A fault in td raised sig: it becomes pending if td catches it,
 * otherwise the process is terminated.  Returns whether it is caught.
 */
bool trapsignal(struct thread *td, int sig);

/* Take a pending signal, if any, on the way to user mode (userret). */
void postsig(void);

/* The system calls. */
long kern_kill(int pid, int sig);
long kern_sigaction(int sig, uintptr_t unew, uintptr_t uold);
long kern_sigprocmask(int how, uintptr_t uset, uintptr_t uold);
long kern_sigreturn(struct trap_frame *f);

/*
 * Machine dependent: make the current thread td run the handler of sig
 * when it returns to user mode, saving its registers and 'mask' on its
 * user stack; and undo that from the frame of a sigreturn call.  Both
 * return 0 or -EFAULT.
 */
int cpu_sendsig(struct thread *td, int sig, const struct sigaction *sa, sigset_t mask);
int cpu_sigreturn(struct trap_frame *f, sigset_t *mask);

#endif
