/*
 * Signals (see <sys/signal.h> for the model).
 *
 * A signal sent to a process is either acted on at once, when its
 * action is to terminate or stop the process (SIGKILL and SIGSTOP
 * always are), or marked pending, for the process or for one thread
 * (tkill, faults).  A pending signal is taken by a thread on its way
 * back to user mode (userret), if it does not block it; a thread
 * waiting in the kernel is woken with EINTR so that this happens soon.
 * Catching one means building a frame on the user stack (cpu_sendsig)
 * that runs the handler and, when it returns, the C library's restorer,
 * which calls sigreturn to resume where the thread was (cpu_sigreturn).
 * A signal blocked by every thread stays pending, even one that would
 * be ignored, as sigtimedwait may take it.
 *
 * A stopped process's threads wait in userret, on p_stopq, as they come
 * to it: those running are made to, those waiting in the kernel are left
 * to finish what they wait for (so that stopping interrupts nothing).
 *
 * The system calls that wait for something other processes do (IPC
 * calls, wait) and are interrupted are made again (td_restart) if the
 * handler asks for it with SA_RESTART, or if no handler ran at all.
 */
#include <sys/core.h>
#include <sys/errno.h>
#include <sys/kernel.h>
#include <sys/machdep.h>
#include <sys/proc.h>
#include <sys/sched.h>
#include <sys/signalvar.h>
#include <sys/sysproto.h>
#include <sys/systm.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <vm/vm_map.h>
#include <machine/frame.h>
#include <machine/vmparam.h>

#define sigbit(sig) ((sigset_t)1 << ((sig) - 1))
#define UNCATCHABLE (sigbit(SIGKILL) | sigbit(SIGSTOP))
#define STOPS       (sigbit(SIGSTOP) | sigbit(SIGTSTP) | sigbit(SIGTTIN) | sigbit(SIGTTOU))
#define HARMLESS    (sigbit(SIGCHLD) | sigbit(SIGCONT) | sigbit(SIGURG) | sigbit(SIGWINCH))

/* Does sig, if not caught, do nothing (its default action, or ignored)? */
static bool ignored(const struct proc *p, int sig)
{
	void (*h)(int) = p->p_sigacts[sig].sa_handler;
	return !(UNCATCHABLE & sigbit(sig)) &&
	       (h == SIG_IGN || (h == SIG_DFL && (HARMLESS & sigbit(sig))));
}

/*
 * p dies of sig (sent as ki; td: a thread it hit, or NULL): frozen first
 * for its core to be dumped, if it is to be.
 */
static void killed(struct proc *p, struct thread *td, int sig, const struct ksiginfo *ki)
{
	if (!core_begin(p, td, sig, ki))
		proc_exit(p, W_EXITCODE(0, sig));
}

/* The default action of a signal that does something: stop, or terminate. */
static void act(struct proc *p, struct thread *td, int sig, const struct ksiginfo *ki)
{
	if (STOPS & sigbit(sig))
		proc_stop(p, sig);
	else
		killed(p, td, sig, ki);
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
	if (parent)
		sched_wake_all(&parent->p_childq, 0);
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
	struct proc *parent = proc_find(p->p_ppid);
	if (parent)
		sched_wake_all(&parent->p_childq, 0);
}

/* Would td take sig now: it does not block it, or waits for it (sigtimedwait)? */
static bool takes(const struct thread *td, int sig)
{
	return !(td->td_sigmask & ~td->td_sigwait & sigbit(sig));
}

/* A thread of p that would take sig, the current one if it can. */
static struct thread *taker(struct proc *p, int sig)
{
	struct thread *td;

	if (curproc == p && takes(curthread, sig))
		return curthread;
	LIST_FOREACH(td, &p->p_threads, td_plist)
		if (takes(td, sig))
			return td;
	return NULL;
}

/* Drop pending stops when continued, and the other way round. */
static void cancel_pending(struct proc *p, sigset_t set)
{
	struct thread *td;

	p->p_sigpending &= ~set;
	LIST_FOREACH(td, &p->p_threads, td_plist)
		td->td_sigpending &= ~set;
}

/*
 * Send sig to p, or to its thread target if not NULL: act on it now, or
 * make it pending and wake a thread that will take it.
 */
static void sendsig(struct proc *p, struct thread *target, int sig, const struct ksiginfo *ki)
{
	const struct sigaction *sa = &p->p_sigacts[sig];

	if (p == &proc0 || (p->p_flags & (P_EXITING | P_ZOMBIE)))
		return;
	if ((p->p_flags & P_DUMPING) && sig != SIGKILL)
		return;                 /* (frozen: <sys/core.h>) */
	if (sig == SIGCONT) {
		proc_continue(p);
		cancel_pending(p, STOPS);
	} else if (STOPS & sigbit(sig)) {
		cancel_pending(p, sigbit(SIGCONT));
	}
	struct thread *td = target ? (takes(target, sig) ? target : NULL) : taker(p, sig);
	bool awaited = td && (td->td_sigwait & sigbit(sig));
	if (td && !awaited && ignored(p, sig))
		return;
	if ((UNCATCHABLE & sigbit(sig)) || (sa->sa_handler == SIG_DFL && td && !awaited)) {
		act(p, td, sig, ki);
		return;
	}
	if (target) {
		target->td_sigpending |= sigbit(sig);
		target->td_siginfo[sig] = *ki;
	} else {
		p->p_sigpending |= sigbit(sig);
		p->p_siginfo[sig] = *ki;
	}
	notify_fire(&p->p_sigwatch, sigbit(sig));       /* (signalfds polled) */
	if (td)
		thread_interrupt(td);
}

void psignal(struct proc *p, int sig)
{
	sendsig(p, NULL, sig, &(struct ksiginfo){ .code = SI_KERNEL });
}

void ksignal(struct proc *p, struct thread *td, int sig, const struct ksiginfo *ki)
{
	sendsig(p, td, sig, ki);
}

struct ksiginfo *sigpending_info(struct proc *p, struct thread *td, int sig)
{
	if (td)
		return td->td_sigpending & sigbit(sig) ? &td->td_siginfo[sig] : NULL;
	return p->p_sigpending & sigbit(sig) ? &p->p_siginfo[sig] : NULL;
}

bool trapsignal(struct thread *td, int sig, int code, uintptr_t addr)
{
	struct proc *p = td->td_proc;
	void (*h)(int) = p->p_sigacts[sig].sa_handler;
	struct ksiginfo ki = { .code = code, .addr = addr };

	if (p->p_flags & P_DUMPING)
		return true;            /* (another thread's fault froze it: this one waits) */
	if (h != SIG_DFL && h != SIG_IGN && !(td->td_sigmask & sigbit(sig))) {
		td->td_sigpending |= sigbit(sig);       /* taken right away, by td */
		td->td_siginfo[sig] = ki;
		return true;
	}
	killed(p, td, sig, &ki);
	return false;
}

/* Take the first of the pending signals in set, td's own first: 0 if none. */
static int dequeue(struct thread *td, sigset_t set, struct ksiginfo *ki)
{
	struct proc *p = td->td_proc;
	int sig;

	if (td->td_sigpending & set) {
		sig = __builtin_ctzll(td->td_sigpending & set) + 1;
		td->td_sigpending &= ~sigbit(sig);
		*ki = td->td_siginfo[sig];
	} else if (p->p_sigpending & set) {
		sig = __builtin_ctzll(p->p_sigpending & set) + 1;
		p->p_sigpending &= ~sigbit(sig);
		*ki = p->p_siginfo[sig];
	} else {
		return 0;
	}
	if (ki->code == SI_TIMER)
		timer_taken(p, ki);
	return sig;
}

static siginfo_t siginfo_of(int sig, const struct ksiginfo *ki)
{
	siginfo_t si = { .si_signo = sig, .si_code = ki->code };
	if (ki->code == SI_TIMER) {
		si.si_timerid = ki->timer;
		si.si_overrun = ki->overrun;
		si.si_value = ki->value;
	} else if (ki->addr) {
		si.si_addr = (void *)ki->addr;
	} else {
		si.si_pid = ki->pid;
		si.si_uid = ki->uid;
	}
	return si;
}

void postsig(void)
{
	struct thread *td = curthread;
	struct proc *p = td->td_proc;
	struct ksiginfo ki;

	int sig = dequeue(td, ~td->td_sigmask, &ki);
	if (!sig)
		return;
	struct sigaction *sa = &p->p_sigacts[sig];
	if (ignored(p, sig))
		return;
	if (sa->sa_handler == SIG_DFL) {
		act(p, td, sig, &ki);
		return;
	}
	/* An interrupted call is made again after the handler, if it asks. */
	if (td->td_restart) {
		if (sa->sa_flags & SA_RESTART)
			frame_restart(td->td_frame, td->td_restart);
		td->td_restart = 0;
	}
	/* The handler returns to the mask before sigsuspend changed it. */
	siginfo_t si = siginfo_of(sig, &ki);
	if (cpu_sendsig(td, sig, sa, td->td_oldmask_set ? td->td_oldmask : td->td_sigmask, &si) < 0) {
		killed(p, td, SIGSEGV, &(struct ksiginfo){ .code = SI_KERNEL });  /* no room on its stack */
		return;
	}
	td->td_oldmask_set = false;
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
	       domain_sees(curproc->p_domain, p->p_domain) &&
	       (curproc->p_cred.uid == 0 || curproc->p_cred.uid == p->p_cred.uid);
}

static struct ksiginfo sender(int code)
{
	return (struct ksiginfo){ .code = code, .pid = curproc->p_pid, .uid = curproc->p_cred.uid };
}

/*
 * kill(pid, sig): pid > 0 is a process, 0 our process group, -1 every
 * process we may signal but ourselves, < -1 the process group -pid.
 * Signal 0 checks without sending.
 */
long sys_kill(struct trap_frame *f)
{
	int pid = frame_arg(f, 0), sig = frame_arg(f, 1);
	struct ksiginfo ki = sender(SI_USER);
	struct proc *p;
	int found = 0, sent = 0;

	if (sig < 0 || sig >= NSIG)
		return -EINVAL;
	int group = pid == 0 ? curproc->p_pgid : -pid;
	LIST_FOREACH(p, &allproc, p_list) {
		bool match = pid > 0 ? p->p_pid == pid : pid == -1 ? p != curproc
								    : p->p_pgid == group;
		if (!match || p == &proc0 || (p->p_flags & P_ZOMBIE) ||
		    !domain_sees(curproc->p_domain, p->p_domain))
			continue;               /* (one we cannot see is not there) */
		found++;
		if (!may_signal(p))
			continue;
		sent++;
		if (sig)
			sendsig(p, NULL, sig, &ki);
	}
	return !found ? -ESRCH : !sent ? -EPERM : 0;
}

/* tkill(tid, sig): to one thread, of our own process or one we may signal. */
long sys_tkill(struct trap_frame *f)
{
	int sig = frame_arg(f, 1);
	struct thread *td = thread_lookup(frame_arg(f, 0));

	if (sig < 0 || sig >= NSIG)
		return -EINVAL;
	if (!td || td->td_proc == &proc0 || td->td_state == TDS_ZOMBIE)
		return -ESRCH;
	if (td->td_proc != curproc && !may_signal(td->td_proc))
		return -EPERM;
	struct ksiginfo ki = sender(SI_TKILL);
	if (sig)
		sendsig(td->td_proc, td, sig, &ki);
	return 0;
}

/* The calls that take a sigset_t take its size too, as Linux's do. */
#define BAD_SETSIZE(f, n) (frame_arg(f, n) != sizeof(sigset_t))

/* sigaction(sig, act, old, sizeof(sigset_t)) */
long sys_sigaction(struct trap_frame *f)
{
	int sig = frame_arg(f, 0);
	uintptr_t unew = frame_arg(f, 1), uold = frame_arg(f, 2);
	struct sigaction *sa, new;

	if (sig <= 0 || sig >= NSIG || BAD_SETSIZE(f, 3))
		return -EINVAL;
	sa = &curproc->p_sigacts[sig];
	if (unew && copyin((void *)unew, &new, sizeof(new)))
		return -EFAULT;
	if (uold && copyout(sa, (void *)uold, sizeof(*sa)))
		return -EFAULT;
	if (!unew)
		return 0;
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
		cancel_pending(curproc, sigbit(sig));
	return 0;
}

/* sigprocmask(how, set, old, sizeof(sigset_t)): this thread's mask. */
long sys_sigprocmask(struct trap_frame *f)
{
	int how = frame_arg(f, 0);
	uintptr_t uset = frame_arg(f, 1), uold = frame_arg(f, 2);
	struct thread *td = curthread;
	sigset_t set;

	if (BAD_SETSIZE(f, 3))
		return -EINVAL;
	if (uset && copyin((void *)uset, &set, sizeof(set)))
		return -EFAULT;
	if (uold && copyout(&td->td_sigmask, (void *)uold, sizeof(sigset_t)))
		return -EFAULT;
	if (!uset)
		return 0;
	switch (how) {
	case SIG_BLOCK:   td->td_sigmask |= set; break;
	case SIG_UNBLOCK: td->td_sigmask &= ~set; break;
	case SIG_SETMASK: td->td_sigmask = set; break;
	default: return -EINVAL;
	}
	td->td_sigmask &= ~UNCATCHABLE;
	return 0;       /* newly unblocked signals are taken in userret() */
}

/*
 * sig_watch(set, sizeof(sigset_t), endpoint, bits) -> 1 if a signal in
 * set is pending for this thread (its own or the process's), else 0;
 * and with bits, the endpoint is notified with them when one is made
 * pending (once): a signalfd's poll, whose signals sigtimedwait takes.
 */
long sys_sig_watch(struct trap_frame *f)
{
	struct proc *p = curproc;
	uint64_t bits = frame_arg(f, 3);
	sigset_t set;

	if (BAD_SETSIZE(f, 1))
		return -EINVAL;
	if (copyin((void *)frame_arg(f, 0), &set, sizeof(set)))
		return -EFAULT;
	set &= ~UNCATCHABLE;
	if (bits && set) {
		struct kobj *ep = handle_get(p, frame_arg(f, 2), KOBJ_ENDPOINT, NULL);
		if (!ep)
			return -EBADF;
		notify_add(&p->p_sigwatch, ep, bits, set);
	}
	return (p->p_sigpending | curthread->td_sigpending) & set ? 1 : 0;
}

/* sigpending(set, sizeof(sigset_t)): what is pending for this thread. */
long sys_sigpending(struct trap_frame *f)
{
	sigset_t set = curproc->p_sigpending | curthread->td_sigpending;

	if (BAD_SETSIZE(f, 1))
		return -EINVAL;
	return copyout(&set, (void *)frame_arg(f, 0), sizeof(set)) ? -EFAULT : 0;
}

/*
 * sigsuspend(mask, sizeof(sigset_t)): wait for a signal with mask in
 * place of ours, which comes back once its handler returns (or at once
 * if no handler runs).  Always -EINTR.
 */
long sys_sigsuspend(struct trap_frame *f)
{
	struct thread *td = curthread;
	sigset_t mask;

	if (BAD_SETSIZE(f, 1))
		return -EINVAL;
	if (copyin((void *)frame_arg(f, 0), &mask, sizeof(mask)))
		return -EFAULT;
	td->td_oldmask = td->td_sigmask;
	td->td_oldmask_set = true;
	td->td_sigmask = mask & ~UNCATCHABLE;
	while (sched_sleep(UINT64_MAX) != -EINTR)
		continue;
	return -EINTR;
}

/*
 * sigtimedwait(set, info, timeout, sizeof(sigset_t)): take one of the
 * signals in set (blocked, as a rule) without running its handler, or
 * wait for one until a relative timeout (NULL: none), -EAGAIN after it.
 * Another signal cuts the wait short (-EINTR).
 */
long sys_sigtimedwait(struct trap_frame *f)
{
	struct thread *td = curthread;
	uintptr_t uinfo = frame_arg(f, 1), utimeout = frame_arg(f, 2);
	uint64_t deadline = UINT64_MAX;
	struct ksiginfo ki;
	sigset_t set;

	if (BAD_SETSIZE(f, 3))
		return -EINVAL;
	if (copyin((void *)frame_arg(f, 0), &set, sizeof(set)))
		return -EFAULT;
	set &= ~UNCATCHABLE;
	if (utimeout) {
		struct timespec ts;
		if (copyin((void *)utimeout, &ts, sizeof(ts)))
			return -EFAULT;
		if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000)
			return -EINVAL;
		uint64_t now = nanouptime();
		if ((uint64_t)ts.tv_sec < (UINT64_MAX - now) / 1000000000 - 1)
			deadline = now + ts.tv_sec * 1000000000ull + ts.tv_nsec;
	}
	for (;;) {
		int sig = dequeue(td, set, &ki);
		if (sig) {
			siginfo_t si = siginfo_of(sig, &ki);
			if (uinfo && copyout(&si, (void *)uinfo, sizeof(si)))
				return -EFAULT;
			return sig;
		}
		uint64_t now = nanouptime();
		if (now >= deadline)
			return -EAGAIN;
		td->td_sigwait = set;
		long r = sched_sleep(deadline - now);
		td->td_sigwait = 0;
		/* Interrupted by one of ours: take it.  By another: let it run. */
		if (r == -EINTR && !((curproc->p_sigpending | td->td_sigpending) & set))
			return -EINTR;
	}
}

/* sigaltstack(new, old): this thread's alternate stack for handlers (SA_ONSTACK). */
long sys_sigaltstack(struct trap_frame *f)
{
	struct thread *td = curthread;
	uintptr_t unew = frame_arg(f, 0), uold = frame_arg(f, 1);
	stack_t ss;

	if (uold) {
		ss = (stack_t){ (void *)td->td_altstack, td->td_altstack ? 0 : SS_DISABLE,
				td->td_altstack_size };
		if (on_altstack(td, frame_user_sp(f)))
			ss.ss_flags = SS_ONSTACK;
		if (copyout(&ss, (void *)uold, sizeof(ss)))
			return -EFAULT;
	}
	if (!unew)
		return 0;
	if (copyin((void *)unew, &ss, sizeof(ss)))
		return -EFAULT;
	if (on_altstack(td, frame_user_sp(f)))
		return -EPERM;
	if (ss.ss_flags == SS_DISABLE) {
		td->td_altstack = 0;
		td->td_altstack_size = 0;
		return 0;
	}
	if (ss.ss_flags & ~SS_ONSTACK)
		return -EINVAL;
	if (ss.ss_size < MINSIGSTKSZ)
		return -ENOMEM;
	if ((uintptr_t)ss.ss_sp >= USER_TOP || ss.ss_size > USER_TOP - (uintptr_t)ss.ss_sp)
		return -EINVAL;
	td->td_altstack = (uintptr_t)ss.ss_sp;
	td->td_altstack_size = ss.ss_size;
	return 0;
}

bool on_altstack(const struct thread *td, uintptr_t sp)
{
	return td->td_altstack && sp - td->td_altstack < td->td_altstack_size;
}

long sys_sigreturn(struct trap_frame *f)
{
	sigset_t mask;

	if (cpu_sigreturn(f, &mask) < 0) {
		proc_exit(curproc, W_EXITCODE(0, SIGSEGV));
		return -EFAULT;
	}
	curthread->td_sigmask = mask & ~UNCATCHABLE;
	return frame_retval(f);         /* (the restored one: the call's result) */
}
