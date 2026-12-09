/*
 * Signals (see <sys/signal.h> for the model).
 *
 * A signal sent to a process is either acted on at once, when its
 * action is to terminate or stop the process (SIGKILL and SIGSTOP
 * always are), or marked pending.  A pending signal is taken by a thread
 * on its way back to user mode (userret), if it does not block it; a
 * thread waiting in the kernel is woken with EINTR so that this happens
 * soon.  Catching one means building a frame on the user stack
 * (cpu_sendsig) that runs the handler and, when it returns, the C
 * library's restorer, which calls sigreturn to resume where the thread
 * was (cpu_sigreturn).
 *
 * A stopped process's threads wait in userret, on p_stopq, as they come
 * to it: those running are made to, those waiting in the kernel are left
 * to finish what they wait for (so that stopping interrupts nothing).
 *
 * The system calls that wait for something other processes do (IPC
 * calls, wait) and are interrupted are made again (td_restart) if the
 * handler asks for it with SA_RESTART, or if no handler ran at all.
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
#define UNCATCHABLE (sigbit(SIGKILL) | sigbit(SIGSTOP))
#define STOPS       (sigbit(SIGSTOP) | sigbit(SIGTSTP) | sigbit(SIGTTIN) | sigbit(SIGTTOU))
#define HARMLESS    (sigbit(SIGCHLD) | sigbit(SIGCONT) | sigbit(SIGWINCH))

/* Does sig, if not caught, do nothing (its default action, or ignored)? */
static bool ignored(const struct proc *p, int sig)
{
	void (*h)(int) = p->p_sigacts[sig].sa_handler;
	return !(UNCATCHABLE & sigbit(sig)) &&
	       (h == SIG_IGN || (h == SIG_DFL && (HARMLESS & sigbit(sig))));
}

/* The default action of a signal that does something: stop, or terminate. */
static void act(struct proc *p, int sig)
{
	if (STOPS & sigbit(sig))
		proc_stop(p, sig);
	else
		proc_exit(p, W_EXITCODE(0, sig));
}

/*
 * Stop p.  Its threads running on other processors are sent through
 * userret, where they wait; the parent can see it (wait with WUNTRACED)
 * and gets SIGCHLD.
 */
void proc_stop(struct proc *p, int sig)
{
	struct thread *td;

	if (p->p_flags & (P_STOPPED | P_EXITING))
		return;
	p->p_flags = (p->p_flags & ~P_CONTNOTE) | P_STOPPED | P_STOPNOTE;
	p->p_stopsig = sig;
	LIST_FOREACH(td, &p->p_threads, td_plist)
		if (td->td_state == TDS_RUNNING && td->td_cpu != this_cpu())
			cpu_send_resched(td->td_cpu);
	sched_wake_all(&p->p_waiters, 0);
	struct proc *parent = proc_find(p->p_ppid);
	if (parent && !(parent->p_sigacts[SIGCHLD].sa_flags & SA_NOCLDSTOP))
		psignal(parent, SIGCHLD);
}

static void proc_continue(struct proc *p)
{
	if (!(p->p_flags & P_STOPPED))
		return;
	p->p_flags = (p->p_flags & ~(P_STOPPED | P_STOPNOTE)) | P_CONTNOTE;
	sched_wake_all(&p->p_stopq, 0);
	sched_wake_all(&p->p_waiters, 0);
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
	/* Continuing cancels stopping, and the other way round. */
	if (sig == SIGCONT) {
		proc_continue(p);
		p->p_sigpending &= ~STOPS;
	} else if (STOPS & sigbit(sig)) {
		p->p_sigpending &= ~sigbit(SIGCONT);
	}
	if (ignored(p, sig))
		return;
	struct thread *td = taker(p, sig);
	if ((UNCATCHABLE & sigbit(sig)) || (sa->sa_handler == SIG_DFL && td)) {
		act(p, sig);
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

	if (ignored(p, sig))
		return;
	if (sa->sa_handler == SIG_DFL) {
		act(p, sig);
		return;
	}
	/* An interrupted call is made again after the handler, if it asks. */
	if (td->td_restart) {
		if (sa->sa_flags & SA_RESTART)
			frame_restart(td->td_frame, td->td_restart);
		td->td_restart = 0;
	}
	if (cpu_sendsig(td, sig, sa, td->td_sigmask) < 0) {
		proc_exit(p, W_EXITCODE(0, SIGSEGV));   /* no room on its stack */
		return;
	}
	if (!(sa->sa_flags & SA_NODEFER))
		td->td_sigmask |= sigbit(sig);
	td->td_sigmask = (td->td_sigmask | sa->sa_mask) & ~UNCATCHABLE;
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
	if (UNCATCHABLE & sigbit(sig))
		return -EINVAL;
	/* The kernel jumps to these: they must be user addresses. */
	if (new.sa_handler != SIG_DFL && new.sa_handler != SIG_IGN &&
	    ((uintptr_t)new.sa_handler >= USER_TOP || !new.sa_restorer ||
	     (uintptr_t)new.sa_restorer >= USER_TOP))
		return -EINVAL;
	new.sa_mask &= ~UNCATCHABLE;
	*sa = new;
	/* Signals now ignored are dropped, even if they are pending. */
	if (ignored(curproc, sig))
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
	td->td_sigmask &= ~UNCATCHABLE;
	return 0;       /* newly unblocked signals are taken in userret() */
}

long sys_sigreturn(struct trap_frame *f)
{
	sigset_t mask;

	if (cpu_sigreturn(f, &mask) < 0) {
		proc_exit(curproc, W_EXITCODE(0, SIGSEGV));
		return -EFAULT;
	}
	curthread->td_sigmask = mask & ~UNCATCHABLE;
	return frame_syscall_num(f);    /* = the restored rax, the call's result */
}
