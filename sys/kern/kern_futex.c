/*
 * Futexes (see <sys/futex.h>): user space's locks sleep here while a
 * word of their memory keeps a value, and are woken by whoever changes
 * it.  The kernel holds no state for a futex nobody waits on.
 *
 * A sleeper waits on one of a few hashed queues, marked with the key of
 * the word it waits for (td_futex, td_futex_space).  A private futex's
 * key is the word's address in its process's address space; a shared
 * one's (no FUTEX_PRIVATE_FLAG) is its physical address, the same in
 * every process that maps the word.  Memory is allocated when it is
 * mapped and never moves, so that stays the word's while it is mapped.
 *
 * Checking the word and queueing happen under the kernel lock, as do
 * the wakeups, so a wakeup that follows a change of the word is never
 * missed.  The word itself is changed by user code on any processor,
 * without the lock: that is what makes the uncontended case free of
 * system calls.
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
#include <vm/pmap.h>
#include <vm/vm_map.h>
#include <machine/frame.h>

#define NQUEUES 64
#define WOKEN   1               /* td_wait_result of a sleeper woken by FUTEX_WAKE */

static struct threadq queues[NQUEUES];

/* A futex: an address in an address space, or (space NULL) a physical one. */
struct futex_key {
	const void *space;
	uintptr_t addr;
};

void futex_init(void)
{
	for (int i = 0; i < NQUEUES; i++)
		TAILQ_INIT(&queues[i]);
}

/* The key of the word at addr in vs, private or shared; false if nothing is there. */
static bool key_of(struct vmspace *vs, uintptr_t addr, bool shared, struct futex_key *k)
{
	paddr_t pa;

	/*
	 * A word in anonymous memory is its space's own, shared or not: the
	 * page it is in may be shared copy-on-write with another space (fork),
	 * which must not take its wakeups.  Memory objects' pages are shared
	 * for good, and are the key.
	 */
	if (!shared || vm_is_anon(vs, addr)) {
		*k = (struct futex_key){ vs, addr };
		return true;
	}
	/* (A page not touched yet gets one: the word is 0 there, as anywhere.) */
	if (!pmap_extract(vs->vs_pmap, addr, &pa, NULL) &&
	    (vm_fault(vs, addr, VM_PROT_READ) || !pmap_extract(vs->vs_pmap, addr, &pa, NULL)))
		return false;
	*k = (struct futex_key){ NULL, pa };
	return true;
}

static struct threadq *queue_of(const struct futex_key *k)
{
	uintptr_t h = (uintptr_t)k->space ^ (k->addr >> 2);
	return &queues[(h ^ h >> 6 ^ h >> 12) % NQUEUES];
}

static bool waits_on(const struct thread *td, const struct futex_key *k)
{
	return td->td_futex == k->addr && td->td_futex_space == k->space;
}

/*
 * A timeout as a deadline (the uptime's): relative, or (abs) a time,
 * CLOCK_MONOTONIC's (which is the uptime) or (realtime) the time of
 * day's.  False if it is not a valid one.
 */
static bool deadline_of(uintptr_t utimeout, bool abs, bool realtime_clock, uint64_t *deadline)
{
	struct timespec ts;
	if (copyin((void *)utimeout, &ts, sizeof(ts)) || ts.tv_sec < 0 ||
	    ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000)
		return false;
	uint64_t now = nanouptime(), limit = (UINT64_MAX - now) / 1000000000 - 1;
	if ((uint64_t)ts.tv_sec > limit) {
		*deadline = UINT64_MAX;
		return true;
	}
	uint64_t t = ts.tv_sec * 1000000000ull + ts.tv_nsec;
	if (!abs) {
		*deadline = now + t;
	} else if (realtime_clock) {
		int64_t left = (int64_t)(t - (uint64_t)realtime());
		*deadline = left > 0 ? now + left : now;
	} else {
		*deadline = t;          /* (passed already: the time is up at once) */
	}
	return true;
}

static long futex_wait(uintptr_t addr, const struct futex_key *k, uint32_t val,
		       uintptr_t utimeout, bool abs, bool realtime_clock, uint32_t bits)
{
	struct thread *td = curthread;
	uint64_t deadline = 0;
	uint32_t cur;

	if (utimeout && !deadline_of(utimeout, abs, realtime_clock, &deadline))
		return -EINVAL;
	if (copyin((void *)addr, &cur, sizeof(cur)))
		return -EFAULT;
	if (cur != val)
		return -EAGAIN;
	if (thread_interrupted(td))
		return -EINTR;
	td->td_futex = k->addr;
	td->td_futex_space = k->space;
	td->td_futex_bits = bits;
	sched_enqueue(queue_of(k), td);
	if (utimeout)
		sched_timeout(td, deadline);
	sched_block();
	td->td_futex = 0;
	td->td_futex_space = NULL;
	/* Woken, a signal (-EINTR), or neither: the time is up. */
	int r = td->td_wait_result;
	return r == WOKEN ? 0 : r ? r : -ETIMEDOUT;
}

/*
 * Wake up to n of k's sleepers (those waiting for one of bits), and
 * move up to m more to wait on k2 instead.  Returns the number woken
 * (and moved, as Linux does, for a requeue).
 */
static long wake(const struct futex_key *k, long n, long m, const struct futex_key *k2,
		 uint32_t bits)
{
	struct threadq *q = queue_of(k), *q2 = m ? queue_of(k2) : NULL;
	struct thread *td, *next;
	long woken = 0, moved = 0;

	TAILQ_FOREACH_SAFE(td, q, td_runq, next) {
		if (!waits_on(td, k) || !(td->td_futex_bits & bits))
			continue;
		if (woken < n) {
			td->td_wait_result = WOKEN;
			sched_wakeup(td);
			woken++;
		} else if (moved < m) {
			TAILQ_REMOVE(q, td, td_runq);
			TAILQ_INSERT_TAIL(q2, td, td_runq);
			td->td_waitq = q2;
			td->td_futex = k2->addr;
			td->td_futex_space = k2->space;
			moved++;
		} else {
			break;
		}
	}
	return woken + moved;
}

void futex_wake_exit(struct vmspace *vs, uintptr_t addr)
{
	struct futex_key k;
	key_of(vs, addr, false, &k);
	if (wake(&k, 1, 0, NULL, FUTEX_BITSET_MATCH_ANY) == 0 && key_of(vs, addr, true, &k))
		wake(&k, 1, 0, NULL, FUTEX_BITSET_MATCH_ANY);
}

/* futex(addr, op, val, timeout or count, addr2, val3) */
long sys_futex(struct trap_frame *f)
{
	uintptr_t addr = frame_arg(f, 0), addr2 = frame_arg(f, 4);
	int op = frame_arg(f, 1) & ~(FUTEX_PRIVATE_FLAG | FUTEX_CLOCK_REALTIME);
	bool shared = !(frame_arg(f, 1) & FUTEX_PRIVATE_FLAG);
	bool realtime_clock = frame_arg(f, 1) & FUTEX_CLOCK_REALTIME;
	uint32_t val = frame_arg(f, 2), val3 = frame_arg(f, 5);
	long count = (long)frame_arg(f, 3);      /* or a timeout */
	struct vmspace *vs = curproc->p_vmspace;
	bool requeue = op == FUTEX_REQUEUE || op == FUTEX_CMP_REQUEUE;
	struct futex_key k, k2;
	uint32_t cur;

	if (addr % sizeof(uint32_t) || (requeue && (addr2 % sizeof(uint32_t) || count < 0)))
		return -EINVAL;
	if ((op == FUTEX_WAIT_BITSET || op == FUTEX_WAKE_BITSET) && !val3)
		return -EINVAL;
	if (realtime_clock && op != FUTEX_WAIT_BITSET)
		return -ENOSYS;         /* (as Linux) */
	if (!key_of(vs, addr, shared, &k) || (requeue && !key_of(vs, addr2, shared, &k2)))
		return -EFAULT;
	switch (op) {
	case FUTEX_WAIT:
		return futex_wait(addr, &k, val, frame_arg(f, 3), false, false,
				  FUTEX_BITSET_MATCH_ANY);
	case FUTEX_WAIT_BITSET:
		return futex_wait(addr, &k, val, frame_arg(f, 3), true, realtime_clock, val3);
	case FUTEX_WAKE:
		return wake(&k, (int)val, 0, NULL, FUTEX_BITSET_MATCH_ANY);
	case FUTEX_WAKE_BITSET:
		return wake(&k, (int)val, 0, NULL, val3);
	case FUTEX_CMP_REQUEUE:
		if (copyin((void *)addr, &cur, sizeof(cur)))
			return -EFAULT;
		if (cur != val3)
			return -EAGAIN;
		/* FALLTHROUGH */
	case FUTEX_REQUEUE:
		return wake(&k, (int)val, count, &k2, FUTEX_BITSET_MATCH_ANY);
	default:
		return -ENOSYS;
	}
}
