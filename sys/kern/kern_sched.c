/*
 * The scheduler.
 *
 * Each CPU has a run queue with NPRIO FIFO lists and a bitmap of the
 * non-empty ones, so picking the next thread is a find-first-set.
 * Threads stay on the CPU they last ran on (cache affinity); a CPU that
 * runs out of work steals from the others.  A thread runs for
 * CONFIG_SCHED_SLICE clock ticks before others of equal priority get a
 * turn; higher priority threads preempt as soon as they become runnable.
 *
 * Everything here runs under the kernel lock, which also serves as the
 * scheduler lock.
 */
#include <sys/cpu.h>
#include <sys/errno.h>
#include <sys/kernel.h>
#include <sys/machdep.h>
#include <sys/proc.h>
#include <sys/sched.h>
#include <sys/systm.h>
#include <machine/cpufunc.h>

static TAILQ_HEAD(, thread) sleepq = TAILQ_HEAD_INITIALIZER(sleepq);

/* ----------------------------------------------------------- run queues */

static void runq_init(struct runq *rq)
{
	for (int i = 0; i < NPRIO; i++)
		TAILQ_INIT(&rq->rq_queues[i]);
	rq->rq_bitmap = 0;
	rq->rq_count = 0;
}

static void runq_add(struct runq *rq, struct thread *td)
{
	TAILQ_INSERT_TAIL(&rq->rq_queues[td->td_prio], td, td_runq);
	rq->rq_bitmap |= 1u << td->td_prio;
	rq->rq_count++;
}

static void runq_remove(struct runq *rq, struct thread *td)
{
	TAILQ_REMOVE(&rq->rq_queues[td->td_prio], td, td_runq);
	if (TAILQ_EMPTY(&rq->rq_queues[td->td_prio]))
		rq->rq_bitmap &= ~(1u << td->td_prio);
	rq->rq_count--;
}

/* Highest priority runnable thread, or NULL. */
static struct thread *runq_first(struct runq *rq)
{
	if (!rq->rq_bitmap)
		return NULL;
	return TAILQ_FIRST(&rq->rq_queues[__builtin_ctz(rq->rq_bitmap)]);
}

static int runq_best_prio(struct runq *rq)
{
	return rq->rq_bitmap ? __builtin_ctz(rq->rq_bitmap) : NPRIO;
}

/* ------------------------------------------------------------ choosing */

static struct thread *choose(struct cpu *c)
{
	struct thread *td = runq_first(&c->runq);

	if (!td) {
		/* Steal the best thread from the busiest-looking other CPU. */
		int best = NPRIO;
		for (unsigned i = 0; i < cpu_count; i++) {
			struct cpu *o = &cpus[i];
			if (o != c && o->online && runq_best_prio(&o->runq) < best) {
				best = runq_best_prio(&o->runq);
				td = runq_first(&o->runq);
			}
		}
	}
	if (td)
		runq_remove(&td->td_cpu->runq, td);
	return td ? td : c->idle;
}

static bool cpu_is_free(struct cpu *c)
{
	return c->online && c->ci_curthread == c->idle && c->runq.rq_count == 0;
}

/*
 * Pick a CPU for a thread that just became runnable: the one it last ran
 * on if that is free (its caches may still be warm), else any free CPU,
 * else the last one again.
 */
static struct cpu *place(struct thread *td)
{
	struct cpu *last = td->td_cpu ? td->td_cpu : this_cpu();

	if (cpu_is_free(last))
		return last;
	for (unsigned i = 0; i < cpu_count; i++)
		if (cpu_is_free(&cpus[i]))
			return &cpus[i];
	return last;
}

/* Is there anything for this (idle) CPU to run, locally or by stealing? */
bool sched_has_work(void)
{
	struct cpu *c = this_cpu();
	if (c->want_resched || c->runq.rq_count)
		return true;
	for (unsigned i = 0; i < cpu_count; i++)
		if (cpus[i].runq.rq_count)
			return true;
	return false;
}

void sched_add(struct thread *td)
{
	KDASSERT(kernel_locked());
	struct cpu *c = place(td);

	td->td_state = TDS_RUNNABLE;
	td->td_cpu = c;
	runq_add(&c->runq, td);

	/* Preempt the target CPU if it is idle or running something less important. */
	if (c->ci_curthread == c->idle || td->td_prio < c->ci_curthread->td_prio) {
		if (c == this_cpu())
			c->want_resched = true;
		else
			cpu_send_resched(c);
	}
}

/*
 * CPU time: what the thread leaving this CPU has had since the last
 * switch here.  (The idle threads' is not anyone's.)  Threads of one
 * process may leave CPUs at once: their process's sum is added to
 * atomically.
 */
static void account(struct cpu *c, struct thread *old)
{
	uint64_t now = nanouptime(), ran = now - c->switched_at;
	c->switched_at = now;
	if (old == c->idle)
		return;
	old->td_runtime += ran;
	__atomic_add_fetch(&old->td_proc->p_runtime, ran, __ATOMIC_RELAXED);
}

uint64_t thread_runtime(const struct thread *td)
{
	return td->td_runtime + (td == curthread ? nanouptime() - this_cpu()->switched_at : 0);
}

uint64_t proc_runtime(const struct proc *p)
{
	uint64_t t = __atomic_load_n(&p->p_runtime, __ATOMIC_RELAXED);
	return t + (p == curproc ? nanouptime() - this_cpu()->switched_at : 0);
}

void sched_switch(void)
{
	KDASSERT(kernel_locked());
	struct cpu *c = this_cpu();
	struct thread *old = c->ci_curthread;

	c->want_resched = false;
	c->slice = CONFIG_SCHED_SLICE;
	if (old->td_state == TDS_RUNNING && old != c->idle) {
		/*
		 * A thread that yields or used up its slice keeps the
		 * processor unless something here is as important: else
		 * sched_add() would send it to an idle processor, which
		 * costs an interrupt and a wakeup for nothing.
		 */
		if (runq_best_prio(&c->runq) > old->td_prio)
			return;
		/* A preempted thread goes to the back of its queue. */
		sched_add(old);
	}

	struct thread *new = choose(c);
	if (new == old) {
		old->td_state = TDS_RUNNING;
		return;
	}
	new->td_state = TDS_RUNNING;
	new->td_cpu = c;
	c->ci_curthread = new;
	account(c, old);
	cpu_switch(old, new);
	/* We are 'old' again, possibly on a different CPU. */
	sched_switch_finish();
}

/* Runs right after every switch, on the new thread's stack. */
void sched_switch_finish(void)
{
	struct cpu *c = this_cpu();
	if (c->reap) {
		thread_free(c->reap);
		c->reap = NULL;
	}
}

void sched_yield(void)
{
	sched_switch();
}

void sched_block(void)
{
	curthread->td_state = TDS_BLOCKED;
	sched_switch();
}

void sched_wakeup(struct thread *td)
{
	sched_dequeue(td);
	if (td->td_state == TDS_BLOCKED)
		sched_add(td);
}

void sched_enqueue(struct threadq *q, struct thread *td)
{
	KDASSERT(!td->td_waitq);
	td->td_waitq = q;
	td->td_wait_result = 0;
	TAILQ_INSERT_TAIL(q, td, td_runq);
}

/* td stops waiting: off its wait queue, and its timeout cancelled. */
void sched_dequeue(struct thread *td)
{
	if (td->td_sleeping) {
		TAILQ_REMOVE(&sleepq, td, td_sleepq);
		td->td_sleeping = false;
	}
	if (td->td_waitq) {
		TAILQ_REMOVE(td->td_waitq, td, td_runq);
		td->td_waitq = NULL;
	}
}

int sched_wait(struct threadq *q)
{
	struct thread *td = curthread;
	sched_enqueue(q, td);
	sched_block();
	return td->td_wait_result;
}

void sched_wake_all(struct threadq *q, int result)
{
	struct thread *td;
	while ((td = TAILQ_FIRST(q))) {
		td->td_wait_result = result;
		sched_wakeup(td);
	}
}

void sched_cancel(struct thread *td, int result)
{
	if (td->td_state != TDS_BLOCKED)
		return;
	td->td_wait_result = result;
	sched_wakeup(td);
}

/*
 * Direct handoff: run td next on this CPU, bypassing the run queues.
 * The current thread must already be blocked.  This is what makes a
 * synchronous IPC round trip cost two thread switches and nothing more.
 */
void sched_switch_to(struct thread *td)
{
	struct cpu *c = this_cpu();
	struct thread *old = c->ci_curthread;

	KDASSERT(old->td_state != TDS_RUNNING);
	td->td_state = TDS_RUNNING;
	td->td_cpu = c;
	c->ci_curthread = td;
	account(c, old);
	cpu_switch(old, td);
	sched_switch_finish();
}

int sched_block_to(struct thread *td)
{
	struct thread *self = curthread;
	self->td_state = TDS_BLOCKED;
	sched_switch_to(td);
	return self->td_wait_result;
}

void sched_timeout(struct thread *td, uint64_t deadline)
{
	struct thread *t;

	td->td_wakeup = deadline;
	/* Keep the sleep queue sorted by wakeup time. */
	TAILQ_FOREACH(t, &sleepq, td_sleepq)
		if (t->td_wakeup > td->td_wakeup)
			break;
	if (t) {
		TAILQ_INSERT_BEFORE(t, td, td_sleepq);
	} else {
		TAILQ_INSERT_TAIL(&sleepq, td, td_sleepq);
	}
	td->td_sleeping = true;
	if (TAILQ_FIRST(&sleepq) == td)         /* the first to wake: this CPU sees to it */
		clock_wakeup_at(deadline);
}

int sched_sleep(uint64_t ns)
{
	struct thread *td = curthread;
	uint64_t now = nanouptime();

	if (thread_interrupted(td))
		return -EINTR;
	td->td_wait_result = 0;
	sched_timeout(td, ns > UINT64_MAX - now ? UINT64_MAX : now + ns);  /* (forever) */
	sched_block();
	return td->td_wait_result;
}

/*
 * From any CPU's clock interrupt, which comes at each tick and at the
 * first sleeper's time (clock_wakeup_at), whichever is first.
 */
uint64_t sched_wakeups(uint64_t now)
{
	struct thread *td;
	while ((td = TAILQ_FIRST(&sleepq)) && td->td_wakeup <= now)
		sched_wakeup(td);
	return td ? td->td_wakeup : UINT64_MAX;
}

void sched_clock(void)
{
	struct cpu *c = this_cpu();

	if (c->ci_curthread == c->idle)
		return;
	rlimit_clock(c->ci_curthread);
	if (--c->slice <= 0)
		c->want_resched = true;
}

/* ---------------------------------------------------------------- idle */

static struct thread idle_threads[MAX_CPUS];

static void init_idle(struct cpu *c, struct thread *td)
{
	runq_init(&c->runq);
	snprintf(td->td_name, sizeof(td->td_name), "idle%u", c->id);
	td->td_proc = &proc0;
	td->td_prio = NPRIO - 1;
	td->td_state = TDS_RUNNING;
	td->td_cpu = c;
	c->idle = td;
	c->ci_curthread = td;
	c->slice = CONFIG_SCHED_SLICE;
}

/*
 * The boot CPU's current context becomes its idle thread.  Its kernel
 * stack is the boot stack, which is never freed.
 */
void sched_init(void)
{
	init_idle(&cpus[0], &idle_threads[0]);
	cpus[0].online = true;
}

void sched_init_cpu(struct cpu *c)
{
	init_idle(c, &idle_threads[c->id]);
}

/*
 * The idle loop.  Interrupts arrive here with the kernel lock free; the
 * trap code takes the lock and switches to any thread that became
 * runnable.  Work can also appear while the idle thread itself runs
 * kernel code (reaping a thread can wake its parent), so look before
 * halting.  Interrupts are disabled between the check and the halt
 * (cpu_idle enables them atomically), so no wakeup IPI can be missed.
 */
void sched_idle(void)
{
	kernel_unlock();
	for (;;) {
		if (sched_has_work()) {
			kernel_lock();
			sched_switch();
			kernel_unlock();
			continue;   /* we were away: look again before halting */
		}
		cpu_idle();
	}
}
