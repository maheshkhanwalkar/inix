/* Calendar time in UTC (local time is localtime.c's). */
#include <errno.h>
#include <stdbool.h>
#include <time.h>
#include <inix/sys.h>

int clock_gettime(clockid_t clock, struct timespec *ts)
{
	struct sys_sysinfo si;
	int64_t ns;
	if (clock == CLOCK_MONOTONIC) {
		ns = sys_clock();
	} else if (clock == CLOCK_REALTIME) {
		sys_sysinfo(&si);
		ns = si.boot_time_ns + (int64_t)si.uptime_ns;
	} else {
		errno = EINVAL;
		return -1;
	}
	ts->tv_sec = ns / 1000000000;
	ts->tv_nsec = ns % 1000000000;
	return 0;
}

time_t time(time_t *t)
{
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	if (t)
		*t = ts.tv_sec;
	return ts.tv_sec;
}

/*
 * Days since 1970-01-01 to a civil date, after Howard Hinnant's
 * days_from_civil algorithm (eras of 400 years starting in March).
 */
struct tm *gmtime_r(const time_t *t, struct tm *tm)
{
	time_t s = *t;
	long days = s / 86400, rem = s % 86400;
	if (rem < 0) {
		rem += 86400;
		days--;
	}
	tm->tm_hour = rem / 3600;
	tm->tm_min = rem / 60 % 60;
	tm->tm_sec = rem % 60;
	tm->tm_wday = (4 + days % 7 + 7) % 7;      /* 1970-01-01 was a Thursday */

	long z = days + 719468;
	long era = (z >= 0 ? z : z - 146096) / 146097;
	long doe = z - era * 146097;
	long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	long mp = (5 * doy + 2) / 153;
	long d = doy - (153 * mp + 2) / 5 + 1;
	long m = mp < 10 ? mp + 3 : mp - 9;
	long y = yoe + era * 400 + (m <= 2);

	tm->tm_year = y - 1900;
	tm->tm_mon = m - 1;
	tm->tm_mday = d;
	bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
	static const int before[12] = { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334 };
	tm->tm_yday = before[m - 1] + d - 1 + (leap && m > 2);
	tm->tm_isdst = 0;
	tm->tm_gmtoff = 0;
	tm->tm_zone = "UTC";
	return tm;
}

struct tm *gmtime(const time_t *t)
{
	static struct tm tm;
	return gmtime_r(t, &tm);
}

/* The inverse: Hinnant's days_from_civil.  (Any month: 12 is next January.) */
time_t timegm(const struct tm *tm)
{
	long y = tm->tm_year + 1900L + tm->tm_mon / 12, m = tm->tm_mon % 12 + 1, d = tm->tm_mday;
	if (m < 1) {
		m += 12;
		y--;
	}
	y -= m <= 2;
	long era = (y >= 0 ? y : y - 399) / 400;
	long yoe = y - era * 400;
	long doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
	long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	long days = era * 146097 + doe - 719468;
	return (time_t)days * 86400 + tm->tm_hour * 3600 + tm->tm_min * 60 + tm->tm_sec;
}
