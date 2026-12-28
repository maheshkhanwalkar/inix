/*
 * Core dumps: freezing a dying process for the dumper, and what the
 * dumper asks about it (see <sys/core.h>).
 *
 * A frozen process is P_DUMPING: its threads wait in userret, as a
 * stopped process's do, and take no signal; sendsig drops all but
 * SIGKILL.  A thread waiting in the kernel when it froze is left to
 * finish, then waits too: its registers are in its frame meanwhile, as
 * they were when it entered the kernel.  There is one dumper; when it
 * goes, the processes frozen for it die as they would have.
 */
#include <sys/core.h>
#include <sys/errno.h>
#include <sys/kobj.h>
#include <sys/machdep.h>
#include <sys/mman.h>
#include <sys/proc.h>
#include <sys/rlimit.h>
#include <sys/sysproto.h>
#include <sys/systm.h>
#include <sys/ucred.h>
#include <sys/wait.h>
#include <vm/vm_map.h>
#include <machine/frame.h>
#include <lib/libkern/libkern.h>

#define sigbit(sig) ((sigset_t)1 << ((sig) - 1))
/* What dumps core, as POSIX says (the default action "A"). */
#define CORE_SIGNALS (sigbit(SIGQUIT) | sigbit(SIGILL) | sigbit(SIGTRAP) | sigbit(SIGABRT) | \
		      sigbit(SIGBUS) | sigbit(SIGFPE) | sigbit(SIGSEGV) | sigbit(SIGSYS) | \
		      sigbit(SIGXCPU) | sigbit(SIGXFSZ))

static struct proc *dumper;             /* who dumps, or NULL */
static struct kobj *dumper_ep;          /* ... the endpoint to notify (a reference) */
static uint64_t dumper_bits;

static void unwatch(void)
{
	if (dumper_ep)
		kobj_unref(dumper_ep);
	dumper = NULL;
	dumper_ep = NULL;
}

/*
 * p dies of sig (sent to it as ki says; td: the thread it hit, or NULL):
 * freeze it for the dumper, if it dumps core.  False: it does not.
 */
bool core_begin(struct proc *p, struct thread *td, int sig, const struct ksiginfo *ki)
{
	struct thread *t;

	if (!(CORE_SIGNALS & sigbit(sig)) || p->p_rlimit[RLIMIT_CORE].cur == 0 ||
	    !dumper || p == dumper || (p->p_flags & (P_EXITING | P_DUMPING)))
		return false;
	if (!ipc_endpoint_alive(dumper_ep)) {
		unwatch();
		return false;
	}
	p->p_flags = (p->p_flags & ~P_CORETAKEN) | P_DUMPING;
	p->p_coresig = sig;
	p->p_coreinfo = *ki;
	p->p_coretid = td ? td->td_tid : 0;
	LIST_FOREACH(t, &p->p_threads, td_plist)
		if (t->td_state == TDS_RUNNING && t->td_cpu != this_cpu())
			cpu_send_resched(t->td_cpu);
	ipc_notify_obj(dumper_ep, dumper_bits);
	return true;
}

/* p (frozen) dies, as it would have, with WCOREFLAG if its core was dumped. */
static void finish(struct proc *p, bool dumped)
{
	proc_exit(p, W_EXITCODE(0, p->p_coresig) | (dumped ? WCOREFLAG : 0));
}

void core_dumper_exit(struct proc *p)
{
	struct proc *q;

	if (p != dumper)
		return;
	unwatch();
	LIST_FOREACH(q, &allproc, p_list)
		if ((q->p_flags & (P_DUMPING | P_EXITING)) == P_DUMPING)
			finish(q, false);
}

static long take(struct core_info *uinfo)
{
	struct proc *p;

	LIST_FOREACH(p, &allproc, p_list)
		if ((p->p_flags & (P_DUMPING | P_CORETAKEN | P_EXITING)) == P_DUMPING)
			break;
	if (!p)
		return -EAGAIN;
	struct core_info info = {
		.pid = p->p_pid, .ppid = p->p_ppid, .pgid = p->p_pgid, .sid = p->p_sid,
		.uid = p->p_cred.uid, .gid = p->p_cred.gid,
		.sig = p->p_coresig, .code = p->p_coreinfo.code, .addr = p->p_coreinfo.addr,
		.limit = p->p_rlimit[RLIMIT_CORE].cur, .nthreads = p->p_nthreads,
		.credchanged = !!(p->p_flags & P_CREDCHANGED),
	};
	strlcpy(info.name, p->p_name, sizeof(info.name));
	if (copyout(&info, uinfo, sizeof(info)))
		return -EFAULT;
	int h = handle_install(curproc, &p->p_kobj, 0);
	if (h >= 0)
		p->p_flags |= P_CORETAKEN;
	return h;
}

static long regions(struct proc *p, struct core_region *out, size_t n)
{
	struct vm_region *r;
	size_t i = 0;

	TAILQ_FOREACH(r, &p->p_vmspace->vs_regions, r_link) {
		struct core_region cr = {
			.start = r->r_start, .end = r->r_end, .prot = r->r_prot,
			.flags = r->r_type == VMR_PHYS || r->r_type == VMR_DMA ? CORE_SKIP : 0,
		};
		if (i < n && copyout(&cr, &out[i], sizeof(cr)))
			return -EFAULT;
		i++;
	}
	return i;
}

static long threads(struct proc *p, struct core_thread *out, size_t n)
{
	struct thread *td;
	struct core_thread ct;
	size_t i = 1;

	/* The thread it hit first (where debuggers look), the others after. */
	uint32_t lead = 0;
	LIST_FOREACH(td, &p->p_threads, td_plist)
		if (!lead || td->td_tid == p->p_coretid)
			lead = td->td_tid;
	if (!lead)
		return 0;
	LIST_FOREACH(td, &p->p_threads, td_plist) {
		size_t at = td->td_tid == lead ? 0 : i++;
		if (at >= n)
			continue;
		memset(&ct, 0, sizeof(ct));
		ct.tid = td->td_tid;
		cpu_core_thread(td, &ct);
		if (copyout(&ct, &out[at], sizeof(ct)))
			return -EFAULT;
	}
	return i;
}

/*
 * (op, handle or endpoint, pointer, n, address): see <sys/core.h>.
 */
long sys_core(struct trap_frame *f)
{
	int op = frame_arg(f, 0);
	void *ptr = (void *)frame_arg(f, 2);
	size_t n = frame_arg(f, 3);

	if (!cred_is_root(&curproc->p_cred))
		return -EPERM;
	if (op == CORE_WATCH) {
		struct kobj *ep = handle_get(curproc, frame_arg(f, 1), KOBJ_ENDPOINT, NULL);
		uint64_t bits = frame_arg(f, 2);
		if (!bits) {
			if (dumper == curproc)
				core_dumper_exit(curproc);
			return 0;
		}
		if (!ep)
			return -EBADF;
		if (dumper && dumper != curproc && ipc_endpoint_alive(dumper_ep))
			return -EBUSY;
		unwatch();
		kobj_ref(ep);
		dumper = curproc;
		dumper_ep = ep;
		dumper_bits = bits;
		return 0;
	}
	if (op == CORE_TAKE)
		return take(ptr);

	struct proc *p = (struct proc *)handle_get(curproc, frame_arg(f, 1), KOBJ_PROC, NULL);
	if (!p)
		return -EBADF;
	if ((p->p_flags & (P_DUMPING | P_EXITING)) != P_DUMPING)
		return -ESRCH;
	switch (op) {
	case CORE_REGIONS:
		return regions(p, ptr, n);
	case CORE_THREADS:
		return threads(p, ptr, n);
	case CORE_READ:
		return vm_copy_core(curproc->p_vmspace, (vaddr_t)ptr, p->p_vmspace,
				    frame_arg(f, 4), n);
	case CORE_DONE:
		finish(p, frame_arg(f, 2) != 0);
		return 0;
	default:
		return -EINVAL;
	}
}
