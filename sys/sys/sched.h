/*
 * Scheduler: per-CPU priority run queues with round robin inside a
 * priority.  All functions must be called with the kernel lock held.
 */
#ifndef _SYS_SCHED_H_
#define _SYS_SCHED_H_

#include <sys/types.h>

struct cpu;
struct thread;

void sched_init(void);              /* boot CPU: turn the boot context into idle */
void sched_init_cpu(struct cpu *c); /* secondary CPU */
void sched_idle(void) __dead;       /* run this CPU's idle loop */

void sched_add(struct thread *td);  /* make a new or woken thread runnable */
void sched_switch(void);            /* pick the next thread to run */
void sched_yield(void);
void sched_block(void);             /* block the current thread */
void sched_wakeup(struct thread *td);
int sched_sleep(uint64_t ns);       /* block for (at least) ns nanoseconds;
				       -EINTR if cancelled first (a signal) */
void sched_clock(void);            /* called from hardclock(): the time slice */
/* Wake the threads whose sleep is over by now; when the next one's is (UINT64_MAX: none). */
uint64_t sched_wakeups(uint64_t now);
bool sched_has_work(void);         /* for the idle loop */
void sched_switch_finish(void);     /* MD switch code calls this afterwards */
void sched_switch_to(struct thread *td); /* hand the CPU directly to td */

/*
 * Wait queues.  sched_wait() blocks the current thread on q and returns
 * the result passed to the wakeup (or the cancellation).
 */
struct threadq;
int sched_wait(struct threadq *q);
/* The pieces of sched_wait, for IPC: queue td on q / take it off again. */
void sched_enqueue(struct threadq *q, struct thread *td);
void sched_dequeue(struct thread *td);
/* Block the current thread (already queued somewhere) and run td next. */
int sched_block_to(struct thread *td);
void sched_wake_all(struct threadq *q, int result);
/*
 * Wake td (about to block) at 'deadline' (nanouptime) if nothing else
 * has: it sees the td_wait_result it had.  Waking it any other way, or
 * sched_dequeue, cancels this.
 */
void sched_timeout(struct thread *td, uint64_t deadline);
/* Abort whatever the (blocked) thread waits for; it sees 'result'. */
void sched_cancel(struct thread *td, int result);

#endif
