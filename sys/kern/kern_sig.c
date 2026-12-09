/*
 * Signals (see <sys/signal.h> for the model).
 *
 * A signal sent to a process is either acted on at once, when its
 * action is to terminate the process (SIGKILL always is), or marked
 * pending.  A pending signal is taken by a thread on its way back to
 * user mode (userret), if it does not block it; a thread waiting in the
 * kernel is woken with EINTR so that this happens soon.  Catching one
 * means building a frame on the user stack (cpu_sendsig) that runs the
 * handler and, when it returns, the C library's restorer, which calls
 * sigreturn to resume where the thread was (cpu_sigreturn).
 */
#include <sys/errno.h>
#include <sys/machdep.h>
#include <sys/proc.h>
#include <sys/sched.h>
#include <sys/signalvar.h>
#include <sys/sysproto.h>
#include <sys/systm.h>
#include <sys/wait.h>
#include <vm/vm_map.h>
#include <machine/frame.h>
#include <machine/vmparam.h>

#define sigbit(sig) ((sigset_t)1 << (sig))

/* Does the default action of sig terminate the process? */
static bool kills(int sig)
{
	return sig != SIGCHLD;
}

/* A thread of p that does not block sig, the current one if it can. */
static struct thread *taker(struct proc *p, int sig)
{
	struct thread *td;

	if (curproc == p && !(curthread->td_sigmask & sigbit(sig)))
		return curthread;
	LIST_FOREACH(td, &p->p_threads, td_plist)
		if (!(td->td_sigmask & sigbit(sig)))
			return td;
	return NULL;
}

void psignal(struct proc *p, int sig)
{
	const struct sigaction *sa = &p->p_sigacts[sig];

	if (p == &proc0 || (p->p_flags & (P_EXITING | P_ZOMBIE)))
		return;
	if (sig != SIGKILL && (sa->sa_handler == SIG_IGN ||
			       (sa->sa_handler == SIG_DFL && !kills(sig))))
		return;
	struct thread *td = taker(p, sig);
	if (sig == SIGKILL || (sa->sa_handler == SIG_DFL && td)) {
		proc_exit(p, W_EXITCODE(0, sig));
		return;
	}
	p->p_sigpending |= sigbit(sig);
	if (td)
		thread_interrupt(td);
}

bool trapsignal(struct thread *td, int sig)
{
	struct proc *p = td->td_proc;
	void (*h)(int) = p->p_sigacts[sig].sa_handler;

	if (h != SIG_DFL && h != SIG_IGN && !(td->td_sigmask & sigbit(sig))) {
		p->p_sigpending |= sigbit(sig);         /* taken right away, by td */
		return true;
	}
	proc_exit(p, W_EXITCODE(0, sig));
	return false;
}

void postsig(void)
{
	struct thread *td = curthread;
	struct proc *p = td->td_proc;
	sigset_t ready = p->p_sigpending & ~td->td_sigmask;

	if (!ready)
		return;
	int sig = __builtin_ctzll(ready);
	struct sigaction *sa = &p->p_sigacts[sig];
	p->p_sigpending &= ~sigbit(sig);

	if (sa->sa_handler == SIG_IGN)
		return;
	if (sa->sa_handler == SIG_DFL) {
		if (kills(sig))
			proc_exit(p, W_EXITCODE(0, sig));
		return;
	}
	if (cpu_sendsig(td, sig, sa, td->td_sigmask) < 0) {
		proc_exit(p, W_EXITCODE(0, SIGSEGV));   /* no room on its stack */
		return;
	}
	if (!(sa->sa_flags & SA_NODEFER))
		td->td_sigmask |= sigbit(sig);
	td->td_sigmask = (td->td_sigmask | sa->sa_mask) & ~sigbit(SIGKILL);
	if (sa->sa_flags & SA_RESETHAND)
		sa->sa_handler = SIG_DFL;
}

/* ------------------------------------------------------- system calls */

/* Root may signal anything but the kernel and init; others their own. */
static bool may_signal(const struct proc *p)
{
	return p != &proc0 && p->p_pid != 1 && !(p->p_flags & P_ZOMBIE) &&
	       (curproc->p_cred.uid == 0 || curproc->p_cred.uid == p->p_cred.uid);
}

/*
 * kill(pid, sig): pid > 0 is a process, 0 our process group, -1 every
 * process we may signal but ourselves, < -1 the process group -pid.
 * Signal 0 checks without sending.
 */
long sys_kill(struct trap_frame *f)
{
	int pid = frame_arg(f, 0), sig = frame_arg(f, 1);
	struct proc *p;
	int found = 0, sent = 0;

	if (sig < 0 || sig >= NSIG)
		return -EINVAL;
	int group = pid == 0 ? curproc->p_pgid : -pid;
	LIST_FOREACH(p, &allproc, p_list) {
		bool match = pid > 0 ? p->p_pid == pid : pid == -1 ? p != curproc
								    : p->p_pgid == group;
		if (!match || p == &proc0 || (p->p_flags & P_ZOMBIE))
			continue;
		found++;
		if (!may_signal(p))
			continue;
		sent++;
		if (sig)
			psignal(p, sig);
	}
	return !found ? -ESRCH : !sent ? -EPERM : 0;
}

long sys_sigaction(struct trap_frame *f)
{
	int sig = frame_arg(f, 0);
	uintptr_t unew = frame_arg(f, 1), uold = frame_arg(f, 2);
	struct sigaction *sa, new;

	if (sig <= 0 || sig >= NSIG)
		return -EINVAL;
	sa = &curproc->p_sigacts[sig];
	if (uold && copyout(sa, (void *)uold, sizeof(*sa)))
		return -EFAULT;
	if (!unew)
		return 0;
	if (copyin((void *)unew, &new, sizeof(new)))
		return -EFAULT;
	if (sig == SIGKILL)
		return -EINVAL;
	/* The kernel jumps to these: they must be user addresses. */
	if (new.sa_handler != SIG_DFL && new.sa_handler != SIG_IGN &&
	    ((uintptr_t)new.sa_handler >= USER_TOP || !new.sa_restorer ||
	     (uintptr_t)new.sa_restorer >= USER_TOP))
		return -EINVAL;
	new.sa_mask &= ~sigbit(SIGKILL);
	*sa = new;
	/* Signals now ignored are dropped, even if they are pending. */
	if (new.sa_handler == SIG_IGN || (new.sa_handler == SIG_DFL && !kills(sig)))
		curproc->p_sigpending &= ~sigbit(sig);
	return 0;
}

long sys_sigprocmask(struct trap_frame *f)
{
	int how = frame_arg(f, 0);
	uintptr_t uset = frame_arg(f, 1), uold = frame_arg(f, 2);
	struct thread *td = curthread;
	sigset_t set;

	if (uold && copyout(&td->td_sigmask, (void *)uold, sizeof(sigset_t)))
		return -EFAULT;
	if (!uset)
		return 0;
	if (copyin((void *)uset, &set, sizeof(set)))
		return -EFAULT;
	switch (how) {
	case SIG_BLOCK:   td->td_sigmask |= set; break;
	case SIG_UNBLOCK: td->td_sigmask &= ~set; break;
	case SIG_SETMASK: td->td_sigmask = set; break;
	default: return -EINVAL;
	}
	td->td_sigmask &= ~sigbit(SIGKILL);
	return 0;       /* newly unblocked signals are taken in userret() */
}

long sys_sigreturn(struct trap_frame *f)
{
	sigset_t mask;

	if (cpu_sigreturn(f, &mask) < 0) {
		proc_exit(curproc, W_EXITCODE(0, SIGSEGV));
		return -EFAULT;
	}
	curthread->td_sigmask = mask & ~sigbit(SIGKILL);
	return frame_syscall_num(f);    /* = the restored rax, the call's result */
}
