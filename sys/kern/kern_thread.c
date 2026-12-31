/*
 * Thread life cycle.
 *
 * Threads are named by a global thread id (tid) so that other objects,
 * IPC reply tokens in particular, can refer to a thread without holding
 * a pointer to it.  A tid is the index into thread_table plus a
 * generation count in the upper bits, so a stale tid never matches a
 * thread that later reuses the same slot.  Tids stay below 2^30: user
 * locks keep the owner's tid in a word's low 30 bits, as in Linux.
 */
#include <sys/clone.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/machdep.h>
#include <sys/proc.h>
#include <sys/sched.h>
#include <sys/signalvar.h>
#include <sys/sysproto.h>
#include <sys/systm.h>
#include <sys/wait.h>
#include <vm/pmap.h>
#include <vm/vm.h>
#include <vm/vm_map.h>
#include <vm/vm_phys.h>
#include <machine/frame.h>
#include <lib/libkern/libkern.h>

#define TID_INDEX_BITS 16
#define TID_GEN_BITS   14
#define TID_INDEX(tid) ((tid) & ((1u << TID_INDEX_BITS) - 1))

struct proc proc0 = { .p_pid = 0, .p_name = "kernel", .p_domain = &domain0 };
unsigned nthreads;

static struct thread *thread_table[CONFIG_MAX_THREADS];
static uint16_t thread_gen[CONFIG_MAX_THREADS];
static unsigned thread_hint;

_Static_assert(CONFIG_MAX_THREADS <= (1 << TID_INDEX_BITS), "tid index too small");

void thread_init(void)
{
	proc0.p_pmap = pmap_kernel();
	proc0.p_kobj.ko_type = KOBJ_PROC;
	proc0.p_kobj.ko_refs = 1;
	LIST_INIT(&proc0.p_threads);
	TAILQ_INIT(&proc0.p_waiters);
	TAILQ_INIT(&proc0.p_childq);
	TAILQ_INIT(&proc0.p_stopq);
	TAILQ_INIT(&proc0.p_lastq);
	TAILQ_INIT(&proc0.p_callers);
	LIST_INIT(&proc0.p_endpoints);
}

static bool tid_assign(struct thread *td)
{
	for (unsigned n = 0; n < CONFIG_MAX_THREADS; n++) {
		unsigned i = (thread_hint + n) % CONFIG_MAX_THREADS;
		if (i == 0 || thread_table[i])
			continue;           /* tid 0 means "no thread" */
		thread_table[i] = td;
		thread_gen[i] = (thread_gen[i] + 1) & ((1u << TID_GEN_BITS) - 1);
		td->td_tid = (uint32_t)thread_gen[i] << TID_INDEX_BITS | i;
		thread_hint = i + 1;
		return true;
	}
	return false;
}

struct thread *thread_lookup(uint32_t tid)
{
	struct thread *td = thread_table[TID_INDEX(tid) % CONFIG_MAX_THREADS];
	return td && td->td_tid == tid ? td : NULL;
}

/* Allocate a thread with a kernel stack; it is not runnable yet. */
struct thread *thread_alloc(struct proc *p, const char *name, int prio)
{
	struct thread *td = kmem_zalloc(sizeof(*td));
	if (!td)
		return NULL;
	paddr_t stack = vm_phys_alloc(KSTACK_ORDER);
	if (!stack || !tid_assign(td)) {
		if (stack)
			vm_phys_free(stack, KSTACK_ORDER);
		kmem_free(td, sizeof(*td));
		return NULL;
	}
	td->td_kstack = phys_to_virt(stack);
	td->td_frame = (struct trap_frame *)((char *)td->td_kstack + KSTACK_SIZE) - 1;
	td->td_proc = p;
	td->td_prio = prio;
	td->td_state = TDS_BLOCKED;
	strlcpy(td->td_name, name, sizeof(td->td_name));
	cpu_thread_init(td);

	LIST_INSERT_HEAD(&p->p_threads, td, td_plist);
	p->p_nthreads++;
	nthreads++;
	res_thread_count(p, 1);
	return td;
}

/* Free a thread that is not running anywhere. */
void thread_free(struct thread *td)
{
	struct proc *p = td->td_proc;

	thread_table[TID_INDEX(td->td_tid)] = NULL;
	LIST_REMOVE(td, td_plist);
	nthreads--;
	res_thread_count(p, -1);
	vm_phys_free(virt_to_phys(td->td_kstack), KSTACK_ORDER);
	kmem_free(td, sizeof(*td));
	if (--p->p_nthreads == 0 && p != &proc0)
		proc_zombie(p);
	else if (p->p_nthreads == 1)
		sched_wake_all(&p->p_lastq, 0);         /* (exec waits for it) */
}

struct thread *kthread_create(void (*fn)(void *), void *arg, const char *name, int prio)
{
	struct thread *td = thread_alloc(&proc0, name, prio);
	if (!td)
		return NULL;
	td->td_kfunc = fn;
	td->td_karg = arg;
	sched_add(td);
	return td;
}

/*
 * First code run by every new thread (called from the MD trampoline with
 * the kernel lock held).  Kernel threads run their function here; user
 * threads return and the trampoline drops into user mode.
 */
void thread_start(void)
{
	sched_switch_finish();
	struct thread *td = curthread;
	if (td->td_kfunc) {
		td->td_kfunc(td->td_karg);
		thread_exit();
	}
	userret();
	kernel_unlock();
}

/*
 * Terminate the current thread.  Its memory is freed after the switch;
 * if it was the last thread of its process, the process exits too.
 * Otherwise its clear-tid word is zeroed and woken: user space learns
 * that way that the thread no longer uses its stack.
 */
void thread_exit(void)
{
	struct thread *td = curthread;
	struct proc *p = td->td_proc;

	if (p != &proc0 && p->p_nthreads == 1)
		proc_exit(p, p->p_status);
	if (td->td_cleartid && !(p->p_flags & P_EXITING)) {
		uint32_t zero = 0;
		if (copyout(&zero, (void *)td->td_cleartid, sizeof(zero)) == 0)
			futex_wake_exit(p->p_vmspace, td->td_cleartid);
	}
	ipc_thread_exit(td);
	td->td_state = TDS_ZOMBIE;
	this_cpu()->reap = td;
	sched_switch();
	panic("thread_exit: zombie %s was rescheduled", td->td_name);
}

/*
 * Work to do before returning to user mode: take a signal, die, or wait
 * while the process is stopped (taking signals that come meanwhile) or
 * frozen for its core to be dumped (taking none).  A system call
 * interrupted with no handler run is made again.
 */
void userret(void)
{
	struct thread *td = curthread;
	struct proc *p = td->td_proc;

	if (td->td_cpucheck)
		rlimit_cpu(td);                 /* may send SIGXCPU or SIGKILL */
	for (;;) {
		if (!td->td_killed && !(p->p_flags & P_DUMPING) &&
		    ((p->p_sigpending | td->td_sigpending) & ~td->td_sigmask))
			postsig();      /* may terminate, stop or freeze the process */
		if (td->td_killed)
			thread_exit();
		if (!(p->p_flags & (P_STOPPED | P_DUMPING)))
			break;
		sched_wait(&p->p_stopq);        /* until SIGCONT, or death */
	}
	/* sigsuspend's mask goes once no handler took a signal. */
	if (td->td_oldmask_set) {
		td->td_sigmask = td->td_oldmask;
		td->td_oldmask_set = false;
	}
	if (td->td_restart) {
		frame_restart(td->td_frame, td->td_restart);
		td->td_restart = 0;
	}
	if (!frame_user_pc_ok(td->td_frame)) {
		printf("%s[%d] thread %#x: return to a non-user address, killed\n",
		       p->p_name, p->p_pid, td->td_tid);
		proc_exit(p, W_EXITCODE(0, SIGSEGV));
		thread_exit();
	}
	if (this_cpu()->want_resched)
		sched_switch();
}

/* ---------------------------------------------------- system calls */

long sys_thread_create(struct trap_frame *f)
{
	if (frame_arg(f, 0) >= USER_TOP || frame_arg(f, 1) > USER_TOP)
		return -EINVAL;         /* (userret would catch it, but say so) */
	int err = res_thread_check(curproc);
	if (err)
		return err;
	struct thread *td = thread_alloc(curproc, "thread", curthread->td_prio);
	if (!td)
		return -ENOMEM;
	td->td_sigmask = curthread->td_sigmask;
	cpu_thread_set_user(td, frame_arg(f, 0), frame_arg(f, 1), frame_arg(f, 2), 0);
	sched_add(td);
	return td->td_tid;
}

/* clone(flags, stack, ptid, ctid, tls): see <sys/clone.h>. */
long sys_clone(struct trap_frame *f)
{
	const unsigned long known = CLONE_THREADS | CLONE_SYSVSEM | CLONE_SETTLS |
		CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID | CLONE_DETACHED | CLONE_CHILD_SETTID;
	unsigned long flags = frame_arg(f, 0);
	uintptr_t stack = frame_arg(f, 1), ptid = frame_arg(f, 2);
	uintptr_t ctid = frame_arg(f, 3), tls = frame_arg(f, 4);

	if ((flags & CLONE_THREADS) != CLONE_THREADS || (flags & ~known))
		return -EINVAL;
	if (!stack || stack > USER_TOP || ((flags & CLONE_SETTLS) && tls >= USER_TOP))
		return -EINVAL;
	int err = res_thread_check(curproc);
	if (err)
		return err;
	struct thread *td = thread_alloc(curproc, "thread", curthread->td_prio);
	if (!td)
		return -EAGAIN;
	td->td_sigmask = curthread->td_sigmask;
	cpu_thread_clone(td, stack);
	if (flags & CLONE_SETTLS)
		cpu_set_tls(td, tls);
	uint32_t tid = td->td_tid;
	if (((flags & CLONE_PARENT_SETTID) && copyout(&tid, (void *)ptid, sizeof(tid))) ||
	    ((flags & CLONE_CHILD_SETTID) && copyout(&tid, (void *)ctid, sizeof(tid)))) {
		thread_free(td);
		return -EFAULT;
	}
	if (flags & CLONE_CHILD_CLEARTID)
		td->td_cleartid = ctid;
	sched_add(td);
	return tid;
}

/*
 * thread_name(tid, name, set): a thread of our own process (tid 0: this
 * one) named, by a string of at most 15 characters (-ENAMETOOLONG), or
 * its name copied out, 16 bytes with its NUL.  For pthread_setname_np
 * and prctl's PR_SET_NAME, as on Linux; a new thread is "thread" until
 * it is named.  (The process's name, ps's, stays its program's.)
 */
long sys_thread_name(struct trap_frame *f)
{
	uint32_t tid = frame_arg(f, 0);
	struct thread *td = tid ? thread_lookup(tid) : curthread;
	void *name = (void *)frame_arg(f, 1);
	char buf[sizeof(td->td_name)];

	if (!td || td->td_proc != curproc || td->td_state == TDS_ZOMBIE)
		return -ESRCH;
	if (!frame_arg(f, 2))
		return copyout(td->td_name, name, sizeof(td->td_name));
	int err = copyinstr(name, buf, sizeof(buf));
	if (err)
		return err;
	strlcpy(td->td_name, buf, sizeof(td->td_name));
	return 0;
}

long sys_thread_exit(struct trap_frame *f)
{
	thread_exit();
}

long sys_yield(struct trap_frame *f)
{
	sched_yield();
	return 0;
}

long sys_sleep(struct trap_frame *f)
{
	return sched_sleep(frame_arg(f, 0));     /* -EINTR when a signal (or death) cuts it short */
}

long sys_set_tid_address(struct trap_frame *f)
{
	uintptr_t addr = frame_arg(f, 0);
	if (addr % sizeof(uint32_t) || addr >= USER_TOP)
		return -EINVAL;
	curthread->td_cleartid = addr;
	return curthread->td_tid;
}

long sys_set_tls(struct trap_frame *f)
{
	if (frame_arg(f, 0) >= USER_TOP)
		return -EINVAL;
	cpu_set_tls(curthread, frame_arg(f, 0));
	return 0;
}
