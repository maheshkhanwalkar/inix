/*
 * strftime: a time as text, in the C locale.
 *
 *	%a %A   day's name, short and long      %b %h %B  month's, likewise
 *	%d %e   day of the month, 01 or " 1"    %j      day of the year, 001
 *	%m      month, 01                       %y %Y   year, 26 and 2026
 *	%H %k   hour, 00 or " 0"                %I %l   on the 12-hour clock
 *	%M %S   minute, second                  %p      AM or PM
 *	%u %w   weekday, 1-7 from Monday, 0-6 from Sunday
 *	%Z %z   zone's name and offset, "+0530" %s      seconds since 1970
 *	%c %D %F %R %T  "%a %b %e %H:%M:%S %Y", "%m/%d/%y", "%Y-%m-%d",
 *	                "%H:%M", "%H:%M:%S"
 *	%n %t %%  newline, tab, %
 *
 * Returns the length, or 0 if it does not fit in max bytes with its NUL.
 */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static const char *const days[] = { "Sunday", "Monday", "Tuesday", "Wednesday",
				    "Thursday", "Friday", "Saturday" };
static const char *const months[] = { "January", "February", "March", "April", "May", "June",
				      "July", "August", "September", "October", "November",
				      "December" };

struct out {
	char *s;
	size_t n, max;
	bool full;
};

static void put(struct out *o, const char *s, size_t len)
{
	if (o->n + len >= o->max) {
		o->full = true;
		return;
	}
	memcpy(o->s + o->n, s, len);
	o->n += len;
}

static void put_fmt(struct out *o, const char *fmt, long v)
{
	char buf[24];
	int len = snprintf(buf, sizeof(buf), fmt, v);
	put(o, buf, (size_t)len);
}

static const char *name(const char *const *names, int n, int i)
{
	return i >= 0 && i < n ? names[i] : "?";
}

static void format(struct out *o, const char *fmt, const struct tm *tm)
{
	for (; *fmt && !o->full; fmt++) {
		if (*fmt != '%' || !fmt[1]) {
			put(o, fmt, 1);
			continue;
		}
		const char *s;
		int h12 = tm->tm_hour % 12 ? tm->tm_hour % 12 : 12;
		switch (*++fmt) {
		case 'a': put(o, name(days, 7, tm->tm_wday), 3); break;
		case 'A': s = name(days, 7, tm->tm_wday), put(o, s, strlen(s)); break;
		case 'b':
		case 'h': put(o, name(months, 12, tm->tm_mon), 3); break;
		case 'B': s = name(months, 12, tm->tm_mon), put(o, s, strlen(s)); break;
		case 'd': put_fmt(o, "%02ld", tm->tm_mday); break;
		case 'e': put_fmt(o, "%2ld", tm->tm_mday); break;
		case 'j': put_fmt(o, "%03ld", tm->tm_yday + 1); break;
		case 'm': put_fmt(o, "%02ld", tm->tm_mon + 1); break;
		case 'y': put_fmt(o, "%02ld", ((tm->tm_year % 100) + 100) % 100); break;
		case 'Y': put_fmt(o, "%ld", tm->tm_year + 1900L); break;
		case 'H': put_fmt(o, "%02ld", tm->tm_hour); break;
		case 'k': put_fmt(o, "%2ld", tm->tm_hour); break;
		case 'I': put_fmt(o, "%02ld", h12); break;
		case 'l': put_fmt(o, "%2ld", h12); break;
		case 'M': put_fmt(o, "%02ld", tm->tm_min); break;
		case 'S': put_fmt(o, "%02ld", tm->tm_sec); break;
		case 'p': put(o, tm->tm_hour < 12 ? "AM" : "PM", 2); break;
		case 'u': put_fmt(o, "%ld", tm->tm_wday ? tm->tm_wday : 7); break;
		case 'w': put_fmt(o, "%ld", tm->tm_wday); break;
		case 'Z': s = tm->tm_zone ? tm->tm_zone : "", put(o, s, strlen(s)); break;
		case 'z': {
			long off = tm->tm_gmtoff, a = off < 0 ? -off : off;
			put(o, off < 0 ? "-" : "+", 1);
			put_fmt(o, "%04ld", a / 3600 * 100 + a / 60 % 60);
			break;
		}
		case 's': {
			struct tm t = *tm;
			put_fmt(o, "%ld", (long)timegm(&t) - tm->tm_gmtoff);
			break;
		}
		case 'c': format(o, "%a %b %e %H:%M:%S %Y", tm); break;
		case 'D': format(o, "%m/%d/%y", tm); break;
		case 'F': format(o, "%Y-%m-%d", tm); break;
		case 'R': format(o, "%H:%M", tm); break;
		case 'T': format(o, "%H:%M:%S", tm); break;
		case 'n': put(o, "\n", 1); break;
		case 't': put(o, "\t", 1); break;
		case '%': put(o, "%", 1); break;
		default: put(o, fmt - 1, 2); break;     /* (as it was) */
		}
	}
}

size_t strftime(char *s, size_t max, const char *fmt, const struct tm *tm)
{
	struct out o = { s, 0, max, max == 0 };
	format(&o, fmt, tm);
	if (o.full)
		return 0;
	s[o.n] = '\0';
	return o.n;
}
