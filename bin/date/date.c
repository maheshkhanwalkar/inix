/*
 * date: show the date and time, or set them, as BSD's date does.
 *
 *	date [-ju] [-a [-]seconds] [-r seconds] [+format] [[[[[cc]yy]mm]dd]HH]MM[.SS]]
 *
 * The time given is in the local time zone, or in UTC with -u; what is
 * left out of it stays as it is now, but for the seconds, 0.  Setting
 * goes through clock_settime, and so to the time server, which steps
 * the clock (and the hardware clock with it); -a slews it instead.
 */
#include <ctype.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/time.h>

static void usage(void)
{
	fprintf(stderr, "usage: date [-ju] [-a [-]seconds] [-r seconds] [+format] "
		"[[[[[cc]yy]mm]dd]HH]MM[.SS]]\n");
	exit(2);
}

/* Two digits at s. */
static int two(const char *s)
{
	return (s[0] - '0') * 10 + (s[1] - '0');
}

/* [[[[[cc]yy]mm]dd]HH]MM[.SS] into *tm, which has the time now. */
static bool parse(const char *s, struct tm *tm)
{
	const char *dot = strchr(s, '.');
	size_t n = dot ? (size_t)(dot - s) : strlen(s);

	for (size_t i = 0; i < n; i++)
		if (!isdigit((unsigned char)s[i]))
			return false;
	if (n < 2 || n > 12 || n % 2)
		return false;
	if (dot && (strlen(dot + 1) != 2 || !isdigit((unsigned char)dot[1]) ||
		    !isdigit((unsigned char)dot[2])))
		return false;

	/* From the right: minutes, hours, day, month, year, century. */
	const char *p = s + n;
	tm->tm_min = two(p -= 2);
	if (p > s)
		tm->tm_hour = two(p -= 2);
	if (p > s)
		tm->tm_mday = two(p -= 2);
	if (p > s)
		tm->tm_mon = two(p -= 2) - 1;
	if (p > s) {
		int yy = two(p -= 2);
		if (p > s)
			tm->tm_year = two(p -= 2) * 100 + yy - 1900;
		else
			tm->tm_year = yy < 69 ? yy + 100 : yy;  /* (POSIX's choice) */
	}
	tm->tm_sec = dot ? two(dot + 1) : 0;
	return tm->tm_min < 60 && tm->tm_hour < 24 && tm->tm_mday >= 1 && tm->tm_mday <= 31 &&
	       tm->tm_mon >= 0 && tm->tm_mon < 12 && tm->tm_sec <= 60;
}

/* "[-]seconds[.fraction]" as a struct timeval. */
static bool parse_offset(const char *s, struct timeval *tv)
{
	char *end;
	double d = strtod(s, &end);
	if (end == s || *end || d > 3600 || d < -3600)
		return false;
	long long us = (long long)(d * 1000000 + (d < 0 ? -0.5 : 0.5));
	tv->tv_sec = us / 1000000;
	tv->tv_usec = us % 1000000;
	if (tv->tv_usec < 0) {
		tv->tv_sec--;
		tv->tv_usec += 1000000;
	}
	return true;
}

int main(int argc, char **argv)
{
	bool utc = false, dry = false;
	const char *format = "%a %b %e %H:%M:%S %Z %Y", *slew = NULL;
	time_t t = time(NULL);
	struct tm tm;
	char *end;
	int c;

	while ((c = getopt(argc, argv, "a:jr:u")) != -1) {
		switch (c) {
		case 'a':
			slew = optarg;
			break;
		case 'j':
			dry = true;
			break;
		case 'r':
			t = strtoll(optarg, &end, 10);
			if (end == optarg || *end)
				usage();
			break;
		case 'u':
			utc = true;
			break;
		default:
			usage();
		}
	}
	argv += optind;
	argc -= optind;
	if (argc && argv[0][0] == '+') {
		format = argv[0] + 1;
		argv++;
		argc--;
	}
	if (argc > 1)
		usage();

	if (slew) {
		struct timeval tv;
		if (argc || !parse_offset(slew, &tv))
			usage();
		if (adjtime(&tv, NULL) < 0) {
			fprintf(stderr, "date: adjtime: %s\n", strerror(errno));
			return 1;
		}
		return 0;
	}

	if (utc)
		gmtime_r(&t, &tm);
	else
		localtime_r(&t, &tm);
	if (argc) {
		if (!parse(argv[0], &tm)) {
			fprintf(stderr, "date: %s: not [[[[[cc]yy]mm]dd]HH]MM[.SS]\n", argv[0]);
			return 2;
		}
		tm.tm_isdst = -1;
		t = utc ? timegm(&tm) : mktime(&tm);
		if (t == (time_t)-1) {
			fprintf(stderr, "date: %s: not a time\n", argv[0]);
			return 1;
		}
		if (!dry) {
			struct timespec ts = { .tv_sec = t };
			if (clock_settime(CLOCK_REALTIME, &ts) < 0) {
				fprintf(stderr, "date: cannot set the time: %s\n", strerror(errno));
				return 1;
			}
		}
		if (utc)
			gmtime_r(&t, &tm);
		else
			localtime_r(&t, &tm);
	}

	char buf[1024];
	if (strftime(buf, sizeof(buf), format, &tm) == 0 && *format)
		return 1;
	puts(buf);
	return 0;
}
