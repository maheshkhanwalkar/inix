/* Global kernel timekeeping. */
#ifndef _SYS_KERNEL_H_
#define _SYS_KERNEL_H_

#include <sys/types.h>

extern const int hz;                 /* clock interrupts per second */

extern volatile uint64_t ticks;      /* clock interrupts since boot (CPU 0) */

/* Called from each CPU's clock interrupt, hz times a second. */
void hardclock(void);

/*
 * Have this CPU's clock interrupt come by deadline (nanouptime) too,
 * not only at its next tick: so that a timed wakeup is on time, not up
 * to a tick late.  (Machine dependent.)
 */
void clock_wakeup_at(uint64_t deadline);
uint64_t clock_events(uint64_t now);    /* kern_clock.c: from the clock interrupt */

/* Monotonic time since boot in nanoseconds (machine dependent). */
uint64_t nanouptime(void);
int64_t boottime_ns(void);              /* the time of day at nanouptime 0 (0: unknown) */

#endif
