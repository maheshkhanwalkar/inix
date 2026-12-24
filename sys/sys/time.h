/*
 * Time values: in nanoseconds (futex timeouts, timers), in microseconds
 * (socket timeouts, interval timers).
 */
#ifndef _SYS_TIME_H_
#define _SYS_TIME_H_

#include <sys/types.h>

struct timespec {
	time_t tv_sec;
	long tv_nsec;
};

struct timeval {
	time_t tv_sec;
	suseconds_t tv_usec;
};

/*
 * An interval timer (SYS_setitimer): it expires after it_value, and then
 * every it_interval (0: once).  Only ITIMER_REAL exists, which sends
 * SIGALRM.
 */
struct itimerval {
	struct timeval it_interval;
	struct timeval it_value;
};

#define ITIMER_REAL     0

/*
 * A timer (SYS_timer_create, up to TIMER_MAX in a process): it expires
 * at it_value, a time from now or with TIMER_ABSTIME on its clock, and
 * then every it_interval (0: once).
 */
struct itimerspec {
	struct timespec it_interval;
	struct timespec it_value;
};

#define TIMER_MAX       32
#define TIMER_ABSTIME   1

/* Clocks (Linux's numbers).  There is no suspending: boot time is monotonic time. */
#define CLOCK_REALTIME  0
#define CLOCK_MONOTONIC 1
#define CLOCK_BOOTTIME  7

#endif
