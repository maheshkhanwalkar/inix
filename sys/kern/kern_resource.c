/*
 * Resource limits (see <sys/rlimit.h>): each process's rlimits, and
 * each domain's limits, and what is counted for them: the threads of
 * each user, and the memory, processes and threads of each domain.
 */
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/proc.h>
#include <sys/rlimit.h>
#include <sys/signalvar.h>
#include <sys/sysproto.h>
#include <sys/systm.h>
#include <vm/vm_map.h>
#include <machine/frame.h>

/* ------------------------------------------------------------- rlimits */

/* The kernel's, which init gets: no limits but the usual ones. */
void rlimit_init(struct proc *p)
{
	for (int i = 0; i < KRLIM_NLIMITS; i++)
		p->p_rlimit[i] = (struct krlimit){ RLIM_INFINITY, RLIM_INFINITY };
	p->p_rlimit[RLIMIT_STACK].cur = CONFIG_USER_STACK_KB * 1024ul;
	p->p_rlimit[RLIMIT_NOFILE] = (struct krlimit){ 1024, 1024 };     /* (libc's table) */
	p->p_rlimit[RLIMIT_CORE].cur = 0;                                 /* (there are none) */
}

/* (resource, const struct krlimit *new, struct krlimit *old): ours, either or both. */
long sys_rlimit(struct trap_frame *f)
{
	unsigned res = frame_arg(f, 0);
	uintptr_t unew = frame_arg(f, 1), uold = frame_arg(f, 2);
	struct krlimit new;

	if (res >= KRLIM_NLIMITS)
		return -EINVAL;
	struct krlimit *lim = &curproc->p_rlimit[res];
	if (unew && copyin((void *)unew, &new, sizeof(new)))
		return -EFAULT;
	if (unew && new.cur > new.max)
		return -EINVAL;
	if (unew && new.max > lim->max && curproc->p_cred.uid != 0)
		return -EPERM;          /* (root of a domain too: the domain's limits hold it) */
	if (uold && copyout(lim, (void *)uold, sizeof(*lim)))
		return -EFAULT;
	if (unew) {
		*lim = new;
		if (res == RLIMIT_AS)
			curproc->p_vmspace->vs_maxsize = new.cur;
		if (res == RLIMIT_CPU)
			curproc->p_xcpu_at = 0;
	}
	return 0;
}

/*
 * From the clock, on the CPU td runs on: have it look at its process's
 * CPU time on its way back to user mode, if that has a limit.
 */
void rlimit_clock(struct thread *td)
{
	if (td->td_proc->p_rlimit[RLIMIT_CPU].cur != RLIM_INFINITY)
		td->td_cpucheck = true;
}

/* On the way to user mode: SIGXCPU or SIGKILL, as RLIMIT_CPU says. */
void rlimit_cpu(struct thread *td)
{
	struct proc *p = td->td_proc;
	struct krlimit *lim = &p->p_rlimit[RLIMIT_CPU];
	uint64_t s = proc_runtime(p) / 1000000000;

	td->td_cpucheck = false;
	if (s >= lim->max) {
		psignal(p, SIGKILL);
	} else if (s >= lim->cur && s >= p->p_xcpu_at) {
		psignal(p, SIGXCPU);
		p->p_xcpu_at = s + 1;           /* (again each second) */
	}
}

/* ------------------------------------------------------------- domains */

/*
 * Domains count what is in them and in the domains nested in them, so
 * each charge goes to d and every domain it is in (domain0 too, which
 * has no limits).
 */

/* Would n more of what used/limit point to (in each) go past a limit, d's or above? */
#define OVER(d, field, n) ({                                                    \
	bool _over = false;                                                     \
	for (const struct domain *_d = (d); _d && !_over; _d = _d->d_parent)    \
		_over = _d->d_limit.field && _d->d_used.field + (n) > _d->d_limit.field; \
	_over;                                                                  \
})
#define COUNT(d, field, n) do {                                                 \
	for (struct domain *_d = (d); _d; _d = _d->d_parent)                    \
		_d->d_used.field += (n);                                        \
} while (0)

int domain_charge_mem(struct domain *d, size_t bytes)
{
	if (OVER(d, mem, bytes))
		return -ENOMEM;
	COUNT(d, mem, bytes);
	return 0;
}

void domain_uncharge_mem(struct domain *d, size_t bytes)
{
	COUNT(d, mem, -bytes);
}

void domain_count_proc(struct domain *d, int n)
{
	COUNT(d, procs, n);
}

/* A process is counted already, when made: may it be? */
int domain_proc_check(const struct domain *d)
{
	return OVER(d, procs, 0) ? -EAGAIN : 0;
}

/* (struct domain_info *): our domain's limits, and what it has. */
long sys_domain_info(struct trap_frame *f)
{
	struct domain *d = curproc->p_domain;
	struct domain_info di = { .id = d->d_id, .limit = d->d_limit, .used = d->d_used };
	return copyout(&di, (void *)frame_arg(f, 0), sizeof(di)) ? -EFAULT : 0;
}

/* ------------------------------------------------------------- users */

/* A user's count of threads (an entry goes with its last). */
struct uidinfo {
	struct uidinfo *ui_next;
	uint32_t ui_uid;
	unsigned ui_threads;
};

static struct uidinfo *uidinfos;

static struct uidinfo *uidinfo_get(uint32_t uid)
{
	struct uidinfo *ui;
	for (ui = uidinfos; ui; ui = ui->ui_next)
		if (ui->ui_uid == uid)
			return ui;
	return NULL;
}

/* Count n more (or fewer) threads for uid. */
static void uid_count(uint32_t uid, int n)
{
	struct uidinfo *ui = uidinfo_get(uid), **pp;
	if (!ui) {
		if (n <= 0 || !(ui = kmem_zalloc(sizeof(*ui))))
			return;         /* (out of memory: the count is low) */
		ui->ui_uid = uid;
		ui->ui_next = uidinfos;
		uidinfos = ui;
	}
	ui->ui_threads = (int)ui->ui_threads + n > 0 ? ui->ui_threads + n : 0;
	if (ui->ui_threads)
		return;
	for (pp = &uidinfos; *pp != ui; pp = &(*pp)->ui_next)
		;
	*pp = ui->ui_next;
	kmem_free(ui, sizeof(*ui));
}

/* May p have another thread?  0, or -EAGAIN. */
int res_thread_check(const struct proc *p)
{
	if (OVER(p->p_domain, threads, 1))
		return -EAGAIN;
	if (cred_is_root(&p->p_cred))
		return 0;
	struct uidinfo *ui = uidinfo_get(p->p_cred.uid);
	if (ui && ui->ui_threads >= p->p_rlimit[RLIMIT_NPROC].cur)
		return -EAGAIN;
	return 0;
}

/* p has n more (or fewer) threads. */
void res_thread_count(const struct proc *p, int n)
{
	if (p == &proc0)
		return;
	uid_count(p->p_cred.uid, n);
	COUNT(p->p_domain, threads, n);
}

/* p's credentials become cr: its threads are cr's user's now. */
void res_set_cred(struct proc *p, const struct cred *cr)
{
	if (p != &proc0 && p->p_cred.uid != cr->uid) {
		uid_count(p->p_cred.uid, -p->p_nthreads);
		uid_count(cr->uid, p->p_nthreads);
	}
	/* Its memory may have what its old self could see: its core is root's. */
	if (p->p_cred.uid != cr->uid || p->p_cred.gid != cr->gid)
		p->p_flags |= P_CREDCHANGED;
	p->p_cred = *cr;
}
