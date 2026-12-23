#ifndef _TIME_H_
#define _TIME_H_

#include <sys/types.h>

struct tm {
	int tm_sec, tm_min, tm_hour;
	int tm_mday, tm_mon, tm_year;   /* month 0-11, years since 1900 */
	int tm_wday, tm_yday, tm_isdst;
};

struct timespec {
	time_t tv_sec;
	long tv_nsec;
};

#define CLOCK_REALTIME  0       /* the time of day, since 1970 (UTC) */
#define CLOCK_MONOTONIC 1       /* since boot */
typedef int clockid_t;

time_t time(time_t *t);
int clock_gettime(clockid_t clock, struct timespec *ts);
struct tm *gmtime_r(const time_t *t, struct tm *tm);
struct tm *gmtime(const time_t *t);
/* The inverse of gmtime: seconds since 1970 for a UTC calendar time. */
time_t timegm(const struct tm *tm);

#endif
