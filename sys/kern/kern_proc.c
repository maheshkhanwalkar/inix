/*
 * Process life cycle.
 *
 *   proc_create  -> threads run ... -> proc_exit -> (last thread freed)
 *   -> proc_zombie -> (last handle closed) -> proc_free
 *
 * proc_exit() may be called by any thread (the process itself or a
 * killer).  It marks every thread for death and releases handles; the
 * address space is torn down only when the last thread is gone, because
 * until then threads on other CPUs may still be running on it.
 */
#include <sys/core.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/kobj.h>
#include <sys/machdep.h>
#include <sys/proc.h>
#include <sys/sched.h>
#include <sys/signalvar.h>
#include <sys/sysinfo.h>
#include <sys/sysproto.h>
#include <sys/systm.h>
#include <sys/wait.h>
#include <vm/vm_map.h>
#include <machine/frame.h>
#include <lib/libkern/libkern.h>

struct proclist allproc = LIST_HEAD_INITIALIZER;
unsigned nprocs;
static int next_pid = 1;


/* ------------------------------------------------------------ domains */

struct domain domain0 = { .d_id = 0, .d_refs = 1 };     /* (never goes) */
static uint32_t next_domain = 1;

bool domain_sees(const struct domain *d, const struct domain *of)
{
	for (; of; of = of->d_parent)
		if (of == d)
			return true;
	return false;
}

struct domain *domain_new(struct domain *d, const struct cred *maker)
{
	struct domain *n = kmem_zalloc(sizeof(*n));
	if (!n)
		return NULL;
	n->d_id = next_domain++;
	n->d_refs = 1;
	n->d_parent = d;
	d->d_refs++;
	if (d != &domain0)
		n->d_charged = d->d_charged;            /* (a jail's jails are the jail's) */
	else
		n->d_charged = cred_is_root(maker) ? CHARGED_DOMAIN | n->d_id : maker->uid;
	return n;
}

void cred_place(struct cred *cr, const struct domain *d)
{
	cr->domain = d->d_id;
	cr->charged = d == &domain0 ? cr->uid : d->d_charged;
}

void domain_put(struct domain *d)
{
	while (d && --d->d_refs == 0) {
		struct domain *parent = d->d_parent;
		kmem_free(d, sizeof(*d));
		d = parent;
	}
}

/* --------------------------------------------------------- processes */

static bool pid_in_use(int pid)
{
	struct proc *p;
	LIST_FOREACH(p, &allproc, p_list)
		if (p->p_pid == pid)
			return true;
	return false;
}

struct proc *proc_create(const char *name, unsigned flags)
{
	struct proc *p = kmem_zalloc(sizeof(*p));
	if (!p)
		return NULL;
	p->p_vmspace = vmspace_create();
	if (!p->p_vmspace) {
		kmem_free(p, sizeof(*p));
		return NULL;
	}
	p->p_pmap = p->p_vmspace->vs_pmap;
	memcpy(p->p_rlimit, curproc->p_rlimit, sizeof(p->p_rlimit));
	p->p_vmspace->vs_maxsize = p->p_rlimit[RLIMIT_AS].cur;
	p->p_kobj.ko_type = KOBJ_PROC;
	p->p_kobj.ko_refs = 1;          /* dropped when the process becomes a zombie */
	p->p_flags = flags;
	p->p_ppid = curproc->p_pid;
	p->p_cred = curproc->p_cred;    /* (the kernel's, for init: root) */
	p->p_domain = curproc->p_domain;
	p->p_domain->d_refs++;
	domain_count_proc(p->p_domain, 1);
	p->p_vmspace->vs_domain = p->p_domain;
	p->p_pgid = curproc->p_pgid;    /* (signal actions start as SIG_DFL) */
	p->p_sid = curproc->p_sid;
	LIST_INIT(&p->p_threads);
	TAILQ_INIT(&p->p_waiters);
	TAILQ_INIT(&p->p_childq);
	TAILQ_INIT(&p->p_stopq);
	TAILQ_INIT(&p->p_lastq);
	TAILQ_INIT(&p->p_vforkq);
	TAILQ_INIT(&p->p_callers);
	LIST_INIT(&p->p_endpoints);
	strlcpy(p->p_name, name, sizeof(p->p_name));

	while (pid_in_use(next_pid))
		next_pid = next_pid >= 99999 ? 1 : next_pid + 1;
	p->p_pid = next_pid++;
	LIST_INSERT_HEAD(&allproc, p, p_list);
	nprocs++;
	return p;
}

struct proc *proc_find(int pid)
{
	struct proc *p;
	LIST_FOREACH(p, &allproc, p_list)
		if (p->p_pid == pid)
			return p;
	return NULL;
}

/* Make a thread die: at its next return to user mode, or now if blocked. */
void thread_kill(struct thread *td)
{
	td->td_killed = true;
	thread_interrupt(td);
}

/*
 * Make a thread go through userret() soon: wake it with EINTR if it
 * waits in the kernel (once the server is done with it, for an IPC
 * call: see kern_ipc.c), or have its CPU reschedule if it runs elsewhere.
 */
bool thread_interrupted(const struct thread *td)
{
	return td->td_killed || ((td->td_proc->p_sigpending | td->td_sigpending) &
				  ~(td->td_sigmask & ~td->td_sigwait));
}

void thread_interrupt(struct thread *td)
{
	if (td->td_state == TDS_BLOCKED && !ipc_hold_interrupt(td))
		sched_cancel(td, -EINTR);
	else if (td->td_state == TDS_RUNNING && td->td_cpu != this_cpu())
		cpu_send_resched(td->td_cpu);
}

void proc_exit(struct proc *p, int status)
{
	if (p->p_flags & P_EXITING)
		return;
	p->p_flags |= P_EXITING;
	p->p_status = status;
	proc_timers_clear(p, true);
	core_dumper_exit(p);

	struct thread *td;
	LIST_FOREACH(td, &p->p_threads, td_plist)
		if (td != curthread)
			thread_kill(td);
	ipc_proc_exit(p);
	handle_close_all(p);
	/* The current thread, if it belongs to p, exits on its way to user mode. */
	if (curproc == p)
		curthread->td_killed = true;
}

/* Called when the last thread of a process has been freed. */
void proc_zombie(struct proc *p)
{
	if (p->p_pid == 1)
		panic("init exited with status %d", p->p_status);
	if (!(p->p_flags & P_EXITING))
		proc_exit(p, 0);
	/* Nothing may have been added since proc_exit() let go of it all. */
	KASSERT(!p->p_handles && LIST_EMPTY(&p->p_endpoints) && !p->p_itimer.t_when);
	for (int i = 0; i < TIMER_MAX; i++)
		KASSERT(!p->p_timers[i]);
	proc_vfork_done(p);
	vmspace_release(p->p_vmspace);
	p->p_vmspace = NULL;
	p->p_pmap = NULL;
	p->p_flags |= P_ZOMBIE;
	sched_wake_all(&p->p_waiters, 0);
	struct proc *parent = proc_find(p->p_ppid);
	if (parent) {
		parent->p_cruntime += p->p_runtime + p->p_cruntime;
		sched_wake_all(&parent->p_childq, 0);
		psignal(parent, SIGCHLD);
	}
	notify_clear(&p->p_sigwatch);
	struct proc_watch *w;
	while ((w = p->p_watches)) {
		p->p_watches = w->next;
		ipc_notify_obj(w->ep, w->bits);
		kobj_unref(w->ep);
		kmem_free(w, sizeof(*w));
	}
	kobj_unref(&p->p_kobj);
}

/* The last reference is gone: forget the process entirely. */
void proc_free(struct proc *p)
{
	KASSERT(p->p_flags & P_ZOMBIE);
	LIST_REMOVE(p, p_list);
	nprocs--;
	domain_count_proc(p->p_domain, -1);
	domain_put(p->p_domain);
	cpu_proc_free(p);
	kmem_free(p, sizeof(*p));
}

/* ---------------------------------------------------- system calls */

long sys_exit(struct trap_frame *f)
{
	proc_exit(curproc, W_EXITCODE((int)frame_arg(f, 0), 0));
	return 0;       /* the thread dies in userret() */
}

long sys_getpid(struct trap_frame *f)
{
	return curproc->p_pid;
}

/*
 * wait(proc, options): the status once the process has exited, or with
 * WUNTRACED once it has stopped, with WCONTINUED once continued (each
 * reported once); WNOHANG fails with EAGAIN rather than wait.
 */
long sys_wait(struct trap_frame *f)
{
	struct proc *p = (struct proc *)handle_get(curproc, frame_arg(f, 0), KOBJ_PROC, NULL);
	int options = frame_arg(f, 1);
	if (!p)
		return -EBADF;
	for (;;) {
		if (p->p_flags & P_ZOMBIE)
			return p->p_status;
		if ((options & WUNTRACED) && (p->p_flags & P_STOPNOTE)) {
			p->p_flags &= ~P_STOPNOTE;
			return W_STOPCODE(p->p_stopsig);
		}
		if ((options & WCONTINUED) && (p->p_flags & P_CONTNOTE)) {
			p->p_flags &= ~P_CONTNOTE;
			return 0xffff;
		}
		if (options & WNOHANG)
			return -EAGAIN;
		if (thread_interrupted(curthread))
			return -EINTR;
		int err = sched_wait(&p->p_waiters);
		if (err)
			return err;
	}
}

/*
 * waitpid(pid, options, int *status): wait for a child of ours to exit,
 * or to stop or continue if options ask (WUNTRACED, WCONTINUED): pid >
 * 0 is that child, -1 any, 0 any of our process group, < -1 any of the
 * group -pid.  Returns the child's pid and its status, 0 with WNOHANG
 * if none has, or -ECHILD if there is none to wait for.  An exit is
 * reported once; the child is gone once its handles are closed too.
 */
long sys_waitpid(struct trap_frame *f)
{
	int pid = frame_arg(f, 0), options = frame_arg(f, 1);
	uintptr_t ustatus = frame_arg(f, 2);
	struct proc *self = curproc, *p;

	for (;;) {
		bool any = false;
		LIST_FOREACH(p, &allproc, p_list) {
			if (p->p_ppid != self->p_pid || p == self || (p->p_flags & P_WAITED))
				continue;
			if (pid > 0 ? p->p_pid != pid : pid == 0 ? p->p_pgid != self->p_pgid :
			    pid < -1 ? p->p_pgid != -pid : false)
				continue;
			any = true;
			int status;
			if (p->p_flags & P_ZOMBIE) {
				p->p_flags |= P_WAITED;
				status = p->p_status;
			} else if ((options & WUNTRACED) && (p->p_flags & P_STOPNOTE)) {
				p->p_flags &= ~P_STOPNOTE;
				status = W_STOPCODE(p->p_stopsig);
			} else if ((options & WCONTINUED) && (p->p_flags & P_CONTNOTE)) {
				p->p_flags &= ~P_CONTNOTE;
				status = 0xffff;
			} else {
				continue;
			}
			if (ustatus && copyout(&status, (void *)ustatus, sizeof(status)))
				return -EFAULT;
			return p->p_pid;
		}
		if (!any)
			return -ECHILD;
		if (options & WNOHANG)
			return 0;
		if (thread_interrupted(curthread))
			return -EINTR;
		int err = sched_wait(&self->p_childq);
		if (err)
			return err;
	}
}

/* Kill a process we hold a handle to (its parent, say): no other check. */
long sys_proc_kill(struct trap_frame *f)
{
	struct proc *p = (struct proc *)handle_get(curproc, frame_arg(f, 0), KOBJ_PROC, NULL);
	if (!p)
		return -EBADF;
	proc_exit(p, W_EXITCODE(0, SIGKILL));
	return 0;
}

/*
 * Notify ep with bits when p exits (at once if it has).  Each endpoint
 * watches a process once: watching again changes the bits.
 */
int proc_watch(struct proc *p, struct kobj *ep, uint64_t bits)
{
	if (p->p_flags & P_ZOMBIE) {
		ipc_notify_obj(ep, bits);
		return 0;
	}
	int n = 0;
	for (struct proc_watch *w = p->p_watches; w; w = w->next, n++) {
		if (w->ep == ep) {
			w->bits = bits;
			return 0;
		}
	}
	if (n == PROC_WATCH_MAX)
		return -ENOSPC;
	struct proc_watch *w = kmem_zalloc(sizeof(*w));
	if (!w)
		return -ENOMEM;
	kobj_ref(ep);
	*w = (struct proc_watch){ p->p_watches, ep, bits };
	p->p_watches = w;
	return 0;
}

/*
 * (process handle, endpoint, bits): have the process's death delivered
 * as a notification, so a server can supervise children while it waits
 * for messages.
 */
long sys_proc_watch(struct trap_frame *f)
{
	struct proc *p = (struct proc *)handle_get(curproc, frame_arg(f, 0), KOBJ_PROC, NULL);
	struct kobj *ep = handle_get(curproc, frame_arg(f, 1), KOBJ_ENDPOINT, NULL);
	if (!p || !ep)
		return -EBADF;
	return proc_watch(p, ep, frame_arg(f, 2));
}

/*
 * (reply token, endpoint, bits): the same for the process waiting on
 * that call, so that a server learns when a client is gone, even one
 * killed before it could say goodbye.
 */
long sys_ipc_watch(struct trap_frame *f)
{
	struct proc *p = ipc_caller(frame_arg(f, 0));
	struct kobj *ep = handle_get(curproc, frame_arg(f, 1), KOBJ_ENDPOINT, NULL);
	if (!ep)
		return -EBADF;
	if (!p)
		return -ESRCH;
	return proc_watch(p, ep, frame_arg(f, 2));
}

/*
 * Is there a process in group pgid, in our session, that we see (to join
 * it)?  As in POSIX, a group lasts until its last process is reaped: the
 * first command of a pipeline may be done before the last is started.
 */
bool pgrp_exists(int pgid)
{
	struct proc *p;
	LIST_FOREACH(p, &allproc, p_list)
		if (p->p_pgid == pgid && p->p_sid == curproc->p_sid && p != &proc0 &&
		    domain_sees(curproc->p_domain, p->p_domain))
			return true;
	return false;
}

/*
 * setpgid(pid, pgid): put process pid (0: us), which is us or a child of
 * ours in our session, in group pgid (0: its own, numbered as it is), a
 * new one of its own or one there is in the session.  A session's leader
 * stays in its group.
 */
long sys_setpgid(struct trap_frame *f)
{
	int pid = frame_arg(f, 0), pgid = frame_arg(f, 1);
	struct proc *p = pid ? proc_find(pid) : curproc;

	if (pid < 0 || pgid < 0)
		return -EINVAL;
	if (!p || (p != curproc && p->p_ppid != curproc->p_pid) || (p->p_flags & P_ZOMBIE))
		return -ESRCH;
	if (!pgid)
		pgid = p->p_pid;
	if (p->p_sid != curproc->p_sid || (p->p_sid == p->p_pid && pgid != p->p_pgid))
		return -EPERM;
	if (pgid != p->p_pid && !pgrp_exists(pgid))
		return -EPERM;
	p->p_pgid = pgid;
	return 0;
}

long sys_getpgid(struct trap_frame *f)
{
	struct proc *p = frame_arg(f, 0) ? proc_find(frame_arg(f, 0)) : curproc;
	return p && !(p->p_flags & P_ZOMBIE) && domain_sees(curproc->p_domain, p->p_domain)
	       ? p->p_pgid : -ESRCH;
}

/*
 * setsid(): a new session, led by us, in a new group of our own, both
 * numbered as we are.  Sessions are for terminals: job control is among
 * the groups of a terminal's session (lib/libtty).  Not if another
 * process is in a group numbered as we are, which would then be in two
 * sessions.  (POSIX refuses any group leader; but spawn makes leaders
 * of processes that were never in another's group.)
 */
long sys_setsid(struct trap_frame *f)
{
	struct proc *self = curproc, *p;

	(void)f;
	LIST_FOREACH(p, &allproc, p_list)
		if (p != self && p != &proc0 && p->p_pgid == self->p_pid)
			return -EPERM;
	self->p_sid = self->p_pgid = self->p_pid;
	return self->p_pid;
}

long sys_getsid(struct trap_frame *f)
{
	struct proc *p = frame_arg(f, 0) ? proc_find(frame_arg(f, 0)) : curproc;
	return p && !(p->p_flags & P_ZOMBIE) && domain_sees(curproc->p_domain, p->p_domain)
	       ? p->p_sid : -ESRCH;
}

/*
 * Information about the process with the smallest pid above 'after'
 * that domain d sees, into upi; returns that pid, or 0 if there is none.
 * Iterating by pid rather than by list position stays consistent while
 * processes come and go.  A parent d does not see is pid 0.
 */
static long proc_info(const struct domain *d, pid_t after, void *upi)
{
	struct proc *p, *best = NULL;

	LIST_FOREACH(p, &allproc, p_list)
		if (p->p_pid > after && (!best || p->p_pid < best->p_pid) &&
		    domain_sees(d, p->p_domain))
			best = p;
	if (!best)
		return 0;
	struct proc *parent = proc_find(best->p_ppid);
	struct proc_info pi = {
		.pid = best->p_pid,
		.ppid = parent && domain_sees(d, parent->p_domain) ? best->p_ppid : 0,
		.nthreads = best->p_nthreads,
		.flags = best->p_flags,
		.mem = best->p_vmspace ? best->p_vmspace->vs_size : 0,
		.uid = best->p_cred.uid,
		.gid = best->p_cred.gid,
		.pgid = best->p_pgid,
		.domain = best->p_domain->d_id,
		.cpu_ns = proc_runtime(best),
		.resident = best->p_vmspace ? best->p_vmspace->vs_resident : 0,
	};
	struct thread *td = LIST_FIRST(&best->p_threads);
	pi.prio = td ? td->td_prio : 0;
	strlcpy(pi.name, best->p_name, sizeof(pi.name));
	return copyout(&pi, upi, sizeof(pi)) ? -EFAULT : best->p_pid;
}

/*
 * (which) -> ns of CPU time: CPUTIME_PROC ours, CPUTIME_THREAD this
 * thread's, CPUTIME_CHILDREN our children's that are gone (and theirs).
 * There is no telling user from system time.
 */
long sys_cputime(struct trap_frame *f)
{
	switch (frame_arg(f, 0)) {
	case CPUTIME_PROC:
		return proc_runtime(curproc);
	case CPUTIME_THREAD:
		return thread_runtime(curthread);
	case CPUTIME_CHILDREN:
		return curproc->p_cruntime;
	default:
		return -EINVAL;
	}
}

/* (after pid, struct proc_info *): as our domain sees them. */
long sys_proc_info(struct trap_frame *f)
{
	return proc_info(curproc->p_domain, frame_arg(f, 0), (void *)frame_arg(f, 1));
}

/*
 * (domain, after pid, struct proc_info *): as domain sees them, for a
 * server of the system's domain answering a client in it (procfs).
 */
long sys_proc_info_in(struct trap_frame *f)
{
	uint32_t id = frame_arg(f, 0);
	struct domain *d = id == 0 ? &domain0 : NULL;
	struct proc *p;

	if (curproc->p_domain != &domain0)
		return -EPERM;
	LIST_FOREACH(p, &allproc, p_list)
		for (struct domain *q = p->p_domain; q && !d; q = q->d_parent)
			if (q->d_id == id)
				d = q;
	if (!d)
		return -ESRCH;
	return proc_info(d, frame_arg(f, 1), (void *)frame_arg(f, 2));
}
