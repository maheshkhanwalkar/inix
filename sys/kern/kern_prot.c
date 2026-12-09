/*
 * Credentials: a process's own, and those of the caller a server is
 * answering (see <sys/ucred.h>).  Only root changes them.
 */
#include <sys/errno.h>
#include <sys/kobj.h>
#include <sys/proc.h>
#include <sys/sysproto.h>
#include <sys/systm.h>
#include <vm/vm_map.h>
#include <machine/frame.h>

/* -------------------------------------------------------- credentials */

long sys_getcred(struct trap_frame *f)
{
	return copyout(&curproc->p_cred, (void *)frame_arg(f, 0), sizeof(struct ucred)) ? -EFAULT : 0;
}

/* Read new credentials from user space and check them. */
static int get_cred(uintptr_t uaddr, struct ucred *cr)
{
	if (curproc->p_cred.uid != 0)
		return -EPERM;
	if (copyin((void *)uaddr, cr, sizeof(*cr)))
		return -EFAULT;
	return cr->ngroups <= NGROUPS_MAX ? 0 : -EINVAL;
}

long sys_setcred(struct trap_frame *f)
{
	struct ucred cr;
	int err = get_cred(frame_arg(f, 0), &cr);
	if (err == 0)
		curproc->p_cred = cr;
	return err;
}

long sys_ipc_cred(struct trap_frame *f)
{
	struct proc *p = ipc_caller(frame_arg(f, 0));
	if (!p)
		return -ESRCH;
	return copyout(&p->p_cred, (void *)frame_arg(f, 1), sizeof(struct ucred)) ? -EFAULT : p->p_pid;
}

long sys_ipc_setcred(struct trap_frame *f)
{
	struct ucred cr;
	struct proc *p = ipc_caller(frame_arg(f, 0));
	int err = get_cred(frame_arg(f, 1), &cr);
	if (err == 0 && !p)
		err = -ESRCH;
	if (err == 0)
		p->p_cred = cr;
	return err;
}
