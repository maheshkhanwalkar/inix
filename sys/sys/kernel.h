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
/* The time of day at nanouptime 0, as the machine had it at boot (0: unknown). */
int64_t boottime_ns(void);

/*
 * The time of day (kern_clock.c, <sys/clock.h>), ns since 1970: now, and
 * at nanouptime 0 as the clock has it at 'now' (it changes as told).
 */
int64_t realtime(void);
int64_t realtime_base(uint64_t now);
void resettodr(void);                   /* write it to the hardware clock */
void clock_shutdown(void);              /* ... if it was set: for reboot */

/* The hardware clock, kept in UTC (machine dependent). */
bool rtc_present(void);
int64_t rtc_gettime(void);              /* seconds since 1970, 0: not a time */
void rtc_settime(int64_t secs);

struct clock_ymdhms {
	int dt_year, dt_mon, dt_day;    /* 1970.., 1..12, 1..31 */
	int dt_wday;                    /* 0..6, Sunday first */
	int dt_hour, dt_min, dt_sec;
};
void clock_secs_to_ymdhms(int64_t secs, struct clock_ymdhms *dt);
int64_t clock_ymdhms_to_secs(const struct clock_ymdhms *dt);

#endif
