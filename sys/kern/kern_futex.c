/*
 * Futexes (see <sys/futex.h>): user space's locks sleep here while a
 * word of their memory keeps a value, and are woken by whoever changes
 * it.  The kernel holds no state for a futex nobody waits on.
 *
 * A sleeper waits on one of a few hashed queues, marked with the word
 * it waits for (td_futex) in its process's address space.  Checking the
 * word and queueing happen under the kernel lock, as do the wakeups, so
 * a wakeup that follows a change of the word is never missed.  The word
 * itself is changed by user code on any processor, without the lock:
 * that is what makes the uncontended case free of system calls.
 */
#include <sys/errno.h>
#include <sys/futex.h>
#include <sys/kernel.h>
#include <sys/proc.h>
#include <sys/sched.h>
#include <sys/signalvar.h>
#include <sys/sysproto.h>
#include <sys/systm.h>
#include <sys/time.h>
#include <vm/vm_map.h>
#include <machine/frame.h>

#define NQUEUES 64
#define WOKEN   1               /* td_wait_result of a sleeper woken by FUTEX_WAKE */

static struct threadq queues[NQUEUES];

void futex_init(void)
{
	for (int i = 0; i < NQUEUES; i++)
		TAILQ_INIT(&queues[i]);
}

static struct threadq *queue_of(const struct vmspace *vs, uintptr_t addr)
{
	uintptr_t h = (uintptr_t)vs ^ (addr >> 2);
	return &queues[(h ^ h >> 6 ^ h >> 12) % NQUEUES];
}

static bool waits_on(const struct thread *td, const struct vmspace *vs, uintptr_t addr)
{
	return td->td_futex == addr && td->td_proc->p_vmspace == vs;
}

/* A relative timeout as a deadline; false if it is not a valid one. */
static bool deadline_of(uintptr_t utimeout, uint64_t *deadline)
{
	struct timespec ts;
	if (copyin((void *)utimeout, &ts, sizeof(ts)) || ts.tv_sec < 0 ||
	    ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000)
		return false;
	uint64_t now = nanouptime(), limit = (UINT64_MAX - now) / 1000000000 - 1;
	*deadline = (uint64_t)ts.tv_sec > limit ? UINT64_MAX
						: now + ts.tv_sec * 1000000000ull + ts.tv_nsec;
	return true;
}

static long futex_wait(uintptr_t addr, uint32_t val, uintptr_t utimeout)
{
	struct thread *td = curthread;
	uint64_t deadline = 0;
	uint32_t cur;

	if (utimeout && !deadline_of(utimeout, &deadline))
		return -EINVAL;
	if (copyin((void *)addr, &cur, sizeof(cur)))
		return -EFAULT;
	if (cur != val)
		return -EAGAIN;
	if (thread_interrupted(td))
		return -EINTR;
	td->td_futex = addr;
	sched_enqueue(queue_of(td->td_proc->p_vmspace, addr), td);
	if (utimeout)
		sched_timeout(td, deadline);
	sched_block();
	td->td_futex = 0;
	/* Woken, a signal (-EINTR), or neither: the time is up. */
	int r = td->td_wait_result;
	return r == WOKEN ? 0 : r ? r : -ETIMEDOUT;
}

/*
 * Wake up to n of addr's sleepers, and move up to m more to wait on
 * addr2 instead.  Returns the number woken (and moved, as Linux does,
 * for a requeue).
 */
long futex_wake(struct vmspace *vs, uintptr_t addr, long n, long m, uintptr_t addr2)
{
	struct threadq *q = queue_of(vs, addr), *q2 = queue_of(vs, addr2);
	struct thread *td, *next;
	long woken = 0, moved = 0;

	TAILQ_FOREACH_SAFE(td, q, td_runq, next) {
		if (!waits_on(td, vs, addr))
			continue;
		if (woken < n) {
			td->td_wait_result = WOKEN;
			sched_wakeup(td);
			woken++;
		} else if (moved < m) {
			TAILQ_REMOVE(q, td, td_runq);
			TAILQ_INSERT_TAIL(q2, td, td_runq);
			td->td_waitq = q2;
			td->td_futex = addr2;
			moved++;
		} else {
			break;
		}
	}
	return woken + moved;
}

/* futex(addr, op, val, timeout or count, addr2, val3) */
long sys_futex(struct trap_frame *f)
{
	uintptr_t addr = frame_arg(f, 0), addr2 = frame_arg(f, 4);
	int op = frame_arg(f, 1) & ~FUTEX_PRIVATE_FLAG;
	uint32_t val = frame_arg(f, 2), val3 = frame_arg(f, 5);
	long count = (long)frame_arg(f, 3);      /* or a timeout */
	struct vmspace *vs = curproc->p_vmspace;
	uint32_t cur;

	if (addr % sizeof(uint32_t) || (op == FUTEX_REQUEUE || op == FUTEX_CMP_REQUEUE ?
					addr2 % sizeof(uint32_t) || count < 0 : false))
		return -EINVAL;
	switch (op) {
	case FUTEX_WAIT:
		return futex_wait(addr, val, frame_arg(f, 3));
	case FUTEX_WAKE:
		return futex_wake(vs, addr, (int)val, 0, 0);
	case FUTEX_CMP_REQUEUE:
		if (copyin((void *)addr, &cur, sizeof(cur)))
			return -EFAULT;
		if (cur != val3)
			return -EAGAIN;
		/* FALLTHROUGH */
	case FUTEX_REQUEUE:
		return futex_wake(vs, addr, (int)val, count, addr2);
	default:
		return -ENOSYS;
	}
}
