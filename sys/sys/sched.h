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
void sched_sleep(uint64_t ns);      /* block for (at least) ns nanoseconds */
void sched_clock(void);
bool sched_has_work(void);         /* for the idle loop */             /* called from hardclock() */
void sched_switch_finish(void);     /* MD switch code calls this afterwards */

#endif
