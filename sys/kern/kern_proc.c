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
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/kobj.h>
#include <sys/machdep.h>
#include <sys/proc.h>
#include <sys/sched.h>
#include <sys/signalvar.h>
#include <sys/systm.h>
#include <vm/vm_map.h>
#include <lib/libkern/libkern.h>

struct proclist allproc = LIST_HEAD_INITIALIZER;
unsigned nprocs;
static int next_pid = 1;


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
	p->p_kobj.ko_type = KOBJ_PROC;
	p->p_kobj.ko_refs = 1;          /* dropped when the process becomes a zombie */
	p->p_flags = flags;
	p->p_ppid = curproc->p_pid;
	p->p_cred = curproc->p_cred;    /* (the kernel's, for init: root) */
	p->p_pgid = curproc->p_pgid;    /* (signal actions start as SIG_DFL) */
	LIST_INIT(&p->p_threads);
	TAILQ_INIT(&p->p_waiters);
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
 * waits in the kernel, or have its CPU reschedule if it runs elsewhere.
 */
void thread_interrupt(struct thread *td)
{
	if (td->td_state == TDS_BLOCKED)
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
	vmspace_destroy(p->p_vmspace);
	p->p_vmspace = NULL;
	p->p_pmap = NULL;
	p->p_flags |= P_ZOMBIE;
	sched_wake_all(&p->p_waiters, 0);
	struct proc *parent = proc_find(p->p_ppid);
	if (parent)
		psignal(parent, SIGCHLD);
	if (p->p_watch) {
		ipc_notify_obj(p->p_watch, p->p_watch_bits);
		kobj_unref(p->p_watch);
		p->p_watch = NULL;
	}
	kobj_unref(&p->p_kobj);
}

/* The last reference is gone: forget the process entirely. */
void proc_free(struct proc *p)
{
	KASSERT(p->p_flags & P_ZOMBIE);
	LIST_REMOVE(p, p_list);
	nprocs--;
	cpu_proc_free(p);
	kmem_free(p, sizeof(*p));
}
