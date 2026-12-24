#ifndef _TIME_H_
#define _TIME_H_

#include <sys/types.h>

struct tm {
	int tm_sec, tm_min, tm_hour;
	int tm_mday, tm_mon, tm_year;   /* month 0-11, years since 1900 */
	int tm_wday, tm_yday, tm_isdst;
	long tm_gmtoff;                 /* seconds east of UTC */
	const char *tm_zone;            /* the zone's abbreviation: "UTC", "PDT" */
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

/*
 * The local time zone (localtime(5)): TZ, else /etc/localtime.  It is
 * read when first needed, and again on tzset() or when it has changed
 * (which is looked at every half a second).  tzname is the names
 * of standard and summer time, timezone the standard offset in seconds
 * west of UTC, daylight whether there is summer time.
 */
extern char *tzname[2];
extern long timezone;
extern int daylight;
void tzset(void);
struct tm *localtime_r(const time_t *t, struct tm *tm);
struct tm *localtime(const time_t *t);
/* The inverse of localtime, fields out of range allowed (and set right). */
time_t mktime(struct tm *tm);
/* Formats tm as fmt says (%Y %m %d %H %M %S %a %b %Z %z ...), at most max bytes. */
size_t strftime(char *s, size_t max, const char *fmt, const struct tm *tm);

#endif
