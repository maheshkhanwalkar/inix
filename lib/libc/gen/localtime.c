/*
 * Local time: the time zone, and the calendar time in it.
 *
 * The zone is a POSIX TZ rule (see localtime(5)): the TZ variable, or,
 * without one, /etc/localtime.  That file holds a rule, a line of text,
 * or is a compiled zoneinfo (TZif) file, whose last line is the rule
 * for times after its table; only that line is read.  No rule, or one
 * that does not parse, is UTC.  So that programs that run on (the
 * panel, a clock) follow a change, it is looked at again (TZ, and the
 * file's inode, size and time) when half a second has passed, and read
 * again if it has changed.
 *
 *	std offset [dst [offset] [,start[/time],end[/time]]]
 *
 * std and dst are names (three letters or more, or anything in <>), an
 * offset is [+-]hh[:mm[:ss]] west of Greenwich (UTC-5 is "5"), and dst
 * is an hour ahead of std unless it says.  A start or end is Jn (day n
 * of 1-365, never counting 29 February), n (day n of 0-365) or Mm.w.d
 * (day d, 0 Sunday, of week w of month m, 5 the last); time is when in
 * the local time then in effect, 02:00 unless it says.  Summer time
 * with no dates is the United States' (M3.2.0,M11.1.0).
 */
#include <fcntl.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

#define ZONE_FILE "/etc/localtime"
#define CHECK_NS  500000000LL     /* how often to see whether the zone has changed */

/* A day of the year a change of time comes on, and when in it. */
struct when {
	char kind;              /* 'J', 'D' (day n, from 0) or 'M' */
	int n, m, w, d;
	long secs;              /* after local midnight */
};

static struct zone {
	char name[2][16];       /* std, dst */
	long off[2];            /* seconds west of Greenwich */
	bool dst;               /* there is summer time */
	struct when start, end;
} zone;
static bool loaded;
static long long checked_at;            /* CLOCK_MONOTONIC, ns */
static char tz_read[64];                /* TZ when it was read ("" if unset) */
static struct stat file_read;           /* the zone file then (st_ino 0: none) */

char *tzname[2] = { zone.name[0], zone.name[1] };
long timezone;
int daylight;

/* ------------------------------------------------------------- parsing */

static const char *parse_name(const char *s, char *name)
{
	size_t n = 0;
	if (*s == '<') {
		for (s++; *s && *s != '>'; s++)
			if (n < 15)
				name[n++] = *s;
		if (*s++ != '>')
			return NULL;
	} else {
		for (; (*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z'); s++)
			if (n < 15)
				name[n++] = *s;
		if (n < 3)
			return NULL;
	}
	name[n] = '\0';
	return s;
}

static const char *parse_num(const char *s, int max, int *n)
{
	if (*s < '0' || *s > '9')
		return NULL;
	for (*n = 0; *s >= '0' && *s <= '9'; s++)
		if ((*n = *n * 10 + (*s - '0')) > max)
			return NULL;
	return s;
}

/* [+-]hh[:mm[:ss]]: seconds.  (A time of day may be -167 to 167 hours.) */
static const char *parse_secs(const char *s, long *secs)
{
	int sign = 1, h, m = 0, sec = 0;
	if (*s == '+' || *s == '-')
		sign = *s++ == '-' ? -1 : 1;
	if (!(s = parse_num(s, 167, &h)))
		return NULL;
	if (*s == ':' && !(s = parse_num(s + 1, 59, &m)))
		return NULL;
	if (*s == ':' && !(s = parse_num(s + 1, 59, &sec)))
		return NULL;
	*secs = sign * (h * 3600L + m * 60L + sec);
	return s;
}

static const char *parse_when(const char *s, struct when *w)
{
	*w = (struct when){ .secs = 2 * 3600 };
	if (*s == 'M') {
		w->kind = 'M';
		if (!(s = parse_num(s + 1, 12, &w->m)) || *s != '.' ||
		    !(s = parse_num(s + 1, 5, &w->w)) || *s != '.' ||
		    !(s = parse_num(s + 1, 6, &w->d)) || w->m < 1 || w->w < 1)
			return NULL;
	} else if (*s == 'J') {
		w->kind = 'J';
		if (!(s = parse_num(s + 1, 365, &w->n)) || w->n < 1)
			return NULL;
	} else {
		w->kind = 'D';
		if (!(s = parse_num(s, 365, &w->n)))
			return NULL;
	}
	if (*s == '/')
		s = parse_secs(s + 1, &w->secs);
	return s;
}

static bool parse_rule(const char *s, struct zone *z)
{
	*z = (struct zone){ 0 };
	if (!(s = parse_name(s, z->name[0])) || !(s = parse_secs(s, &z->off[0])))
		return false;
	if (!*s || *s == '\n')
		return true;
	if (!(s = parse_name(s, z->name[1])))
		return false;
	z->dst = true;
	z->off[1] = z->off[0] - 3600;
	if (*s && *s != ',' && *s != '\n' && !(s = parse_secs(s, &z->off[1])))
		return false;
	if (*s != ',')
		s = ",M3.2.0,M11.1.0";
	if (!(s = parse_when(s + 1, &z->start)) || *s != ',' || !(s = parse_when(s + 1, &z->end)))
		return false;
	return !*s || *s == '\n';
}

/*
 * The rule in a zone file: its first line, or a TZif file's last.
 * (Zoneinfo files are a few KiB; a bigger file is not one.)
 */
static bool read_rule(const char *path, char *rule, size_t size)
{
	static char buf[8192];
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return false;
	if (fstat(fd, &file_read) < 0)
		file_read.st_ino = 0;
	ssize_t n = 0, got;
	while (n < (ssize_t)sizeof(buf) && (got = read(fd, buf + n, sizeof(buf) - n)) > 0)
		n += got;
	close(fd);
	if (n <= 0 || n == sizeof(buf))
		return false;
	buf[n] = '\0';
	const char *s = buf;
	if (memcmp(buf, "TZif", 4) == 0) {        /* (binary, NULs and all) */
		ssize_t end = n;
		while (end > 0 && buf[end - 1] == '\n')
			buf[--end] = '\0';
		ssize_t i = end;
		while (i > 0 && buf[i - 1] != '\n')
			i--;
		if (i == 0)
			return false;
		s = buf + i;
	}
	size_t len = strcspn(s, "\n");
	if (len >= size)
		return false;
	memcpy(rule, s, len);
	rule[len] = '\0';
	return true;
}

static long long monotonic(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* The file the zone comes from: TZ's (":file"), /etc/localtime's, or none. */
static const char *zone_path(const char *tz)
{
	if (tz && *tz == ':')
		return tz + 1;
	return !tz || !*tz ? ZONE_FILE : NULL;
}

/* Whether TZ or the zone file is not as it was when last read. */
static bool changed(void)
{
	const char *tz = getenv("TZ"), *path = zone_path(tz);
	if (strncmp(tz ? tz : "", tz_read, sizeof(tz_read) - 1) != 0)
		return true;
	struct stat st;
	if (!path || stat(path, &st) < 0)
		return path && file_read.st_ino != 0;
	return st.st_ino != file_read.st_ino || st.st_dev != file_read.st_dev ||
	       st.st_size != file_read.st_size || st.st_mtime != file_read.st_mtime;
}

void tzset(void)
{
	char rule[64];
	const char *tz = getenv("TZ");
	strncpy(tz_read, tz ? tz : "", sizeof(tz_read) - 1);
	file_read.st_ino = 0;
	if (tz && *tz == ':')
		tz = read_rule(tz + 1, rule, sizeof(rule)) ? rule : NULL;
	else if (!tz || !*tz)
		tz = read_rule(ZONE_FILE, rule, sizeof(rule)) ? rule : NULL;
	if (!tz || !parse_rule(tz, &zone))
		parse_rule("UTC0", &zone);
	timezone = zone.off[0];
	daylight = zone.dst;
	loaded = true;
	checked_at = monotonic();
}

static void load(void)
{
	if (loaded && monotonic() - checked_at < CHECK_NS)
		return;
	if (!loaded || changed())
		tzset();
	checked_at = monotonic();
}

/* ---------------------------------------------------------- summer time */

static bool leap(long y)
{
	return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
}

/* Days from 1970 to day `yday` (from 0) of year y. */
static long day_of(long y, int yday)
{
	struct tm tm = { .tm_year = y - 1900, .tm_mday = 1 };
	return timegm(&tm) / 86400 + yday;
}

/* When, in UTC, the change w comes in year y, off being the offset before it. */
static time_t change(long y, const struct when *w, long off)
{
	long day;
	if (w->kind == 'J') {
		day = day_of(y, w->n - 1 + (leap(y) && w->n >= 60));
	} else if (w->kind == 'D') {
		day = day_of(y, w->n);
	} else {
		static const int mdays[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
		struct tm tm = { .tm_year = y - 1900, .tm_mon = w->m - 1, .tm_mday = 1 };
		long first = timegm(&tm) / 86400;
		int wday = (int)((first + 4) % 7);  /* 1970-01-01 was a Thursday */
		int mday = 1 + (w->d - wday + 7) % 7 + (w->w - 1) * 7;
		int len = mdays[w->m - 1] + (w->m == 2 && leap(y));
		while (mday > len)
			mday -= 7;
		day = first + mday - 1;
	}
	return (time_t)day * 86400 + w->secs + off;
}

/* Whether t (UTC) is in summer time. */
static bool is_dst(time_t t)
{
	if (!zone.dst)
		return false;
	struct tm tm;
	time_t local = t - zone.off[0];
	gmtime_r(&local, &tm);
	long y = tm.tm_year + 1900L;
	time_t start = change(y, &zone.start, zone.off[0]);
	time_t end = change(y, &zone.end, zone.off[1]);
	if (start < end)
		return t >= start && t < end;
	return t < end || t >= start;   /* (the south: summer spans the new year) */
}

/* --------------------------------------------------------------- times */

struct tm *localtime_r(const time_t *t, struct tm *tm)
{
	load();
	int dst = is_dst(*t);
	time_t local = *t - zone.off[dst];
	gmtime_r(&local, tm);
	tm->tm_isdst = dst;
	tm->tm_gmtoff = -zone.off[dst];
	tm->tm_zone = zone.name[dst];
	return tm;
}

struct tm *localtime(const time_t *t)
{
	static struct tm tm;
	return localtime_r(t, &tm);
}

/*
 * The inverse, fields out of range allowed (and set right).  A time
 * that comes twice (as summer time ends) is taken as tm_isdst says,
 * the first if it is negative; one that never comes (as it starts) as
 * if the clocks had not yet changed.
 */
time_t mktime(struct tm *tm)
{
	load();
	time_t local = timegm(tm);
	time_t t;
	if (tm->tm_isdst > 0 && zone.dst)
		t = local + zone.off[1];
	else if (tm->tm_isdst == 0 || !zone.dst)
		t = local + zone.off[0];
	else if (is_dst(local + zone.off[1]))
		t = local + zone.off[1];
	else
		t = local + zone.off[0];
	localtime_r(&t, tm);
	return t;
}
