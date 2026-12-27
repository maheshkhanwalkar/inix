/*
 * fork: a new process that is a copy of the caller.
 *
 * Processes are made from a program by spawn; fork is for programs that
 * want a copy of themselves running beside them (a server's workers, a
 * shell's subshells, a daemon detaching).  It copies nothing it need not:
 *
 * - The address space is shared copy-on-write (vmspace_fork): each page
 *   is read-only in both until one of them writes it.  Memory objects
 *   stay shared; device and DMA memory stay the parent's.
 * - The handle table is copied, each handle at its number, as the
 *   child's memory (libc's descriptor table) names them.  Open files,
 *   pipes and sockets are then the same in both, positions included (a
 *   file's server keeps them, by badge).  Endpoints stay the parent's to
 *   receive from: the child may call them, not serve them.
 * - One thread: the caller's, its registers, FPU state, TLS pointer,
 *   signal mask and alternate stack, returning 0.
 * - Credentials, domain, process group, limits, priority, signal
 *   actions and the namespace are the parent's; pending signals, timers
 *   and CPU time start anew.
 */
#include <sys/errno.h>
#include <sys/kobj.h>
#include <sys/machdep.h>
#include <sys/proc.h>
#include <sys/sched.h>
#include <sys/sysproto.h>
#include <sys/systm.h>
#include <sys/wait.h>
#include <vm/vm_map.h>
#include <machine/frame.h>
#include <lib/libkern/libkern.h>

/*
 * fork(flags, int *pid) -> in the parent, a handle to the child (whose
 * pid goes to *pid); in the child, 0.  No flags yet.
 */
long sys_fork(struct trap_frame *f)
{
	struct proc *parent = curproc;
	struct thread *self = curthread;
	int err;

	if (frame_arg(f, 0))
		return -EINVAL;
	if ((err = domain_proc_check(parent->p_domain)) || (err = res_thread_check(parent)))
		return err;
	struct proc *p = proc_create(parent->p_name, parent->p_flags & (P_DRIVER | P_CLOCK));
	if (!p)
		return -ENOMEM;
	memcpy(p->p_sigacts, parent->p_sigacts, sizeof(p->p_sigacts));
	p->p_ns = parent->p_ns;
	/* (Before the copy, so the child's says it too: no matter.) */
	if (copyout(&p->p_pid, (void *)frame_arg(f, 1), sizeof(p->p_pid))) {
		err = -EFAULT;
		goto fail;
	}
	if ((err = vmspace_fork(p->p_vmspace, parent->p_vmspace)) ||
	    (err = handle_fork(p, parent)))
		goto fail;

	struct thread *td = thread_alloc(p, self->td_name, self->td_prio);
	if (!td) {
		err = -ENOMEM;
		goto fail;
	}
	td->td_sigmask = self->td_sigmask;
	td->td_altstack = self->td_altstack;
	td->td_altstack_size = self->td_altstack_size;
	cpu_thread_clone(td, frame_user_sp(self->td_frame));   /* (returns 0) */

	int h = handle_install(parent, &p->p_kobj, 0);
	if (h < 0) {
		thread_free(td);        /* (makes p a zombie) */
		return h;
	}
	sched_add(td);
	return h;

fail:
	/* No threads yet: exit and dispose of the process directly. */
	proc_exit(p, W_EXITCODE(127, 0));
	proc_zombie(p);
	return err;
}
