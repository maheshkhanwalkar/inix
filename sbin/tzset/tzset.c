/*
 * tzset: show or set the system's time zone.
 *
 *   tzset [zone | rule | file]
 *   tzset -l [area]
 *
 * The time zone is /etc/localtime (localtime(5)): a POSIX TZ rule on a
 * line, or a compiled zoneinfo file.  A zone is a name in
 * /share/zoneinfo ("Europe/Berlin"), whose file is such a rule; a rule
 * is taken as it is, once checked; a file (a path starting with / or .)
 * is copied, rule or compiled.  /etc/localtime is replaced whole
 * (written beside it and renamed over it), so that programs, which look
 * at its inode, size and time, see the change.  Only root may set it.
 *
 * Without an operand, tzset shows the rule and the local time; -l lists
 * the zones (of an area: "Europe").
 */
#include <ctype.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define LOCALTIME       "/etc/localtime"
#define ZONEINFO        "/share/zoneinfo"
#define MAX_ZONE        (64 * 1024)     /* a zone file's bytes, at most */
#define MAX_RULE        128

static void usage(void)
{
	fprintf(stderr, "usage: tzset [zone | rule | file]\n       tzset -l [area]\n");
	exit(2);
}

/* ----------------------------------------------------- checking a rule */

/* A zone's name: three letters or more, or <three or more of A-Za-z0-9+->. */
static const char *rule_name(const char *p)
{
	const char *s = p;
	if (*p == '<') {
		for (p++; isalnum((unsigned char)*p) || *p == '+' || *p == '-'; p++)
			continue;
		return *p == '>' && p - s - 1 >= 3 ? p + 1 : NULL;
	}
	while (isalpha((unsigned char)*p))
		p++;
	return p - s >= 3 ? p : NULL;
}

/* [+-]hh[:mm[:ss]], the hours up to max (an offset 24, a change's time 167). */
static const char *rule_time(const char *p, int max)
{
	if (*p == '+' || *p == '-')
		p++;
	int h = 0, n = 0;
	for (; isdigit((unsigned char)*p) && n < 3; n++)
		h = h * 10 + *p++ - '0';
	if (n == 0 || h > max)
		return NULL;
	for (int i = 0; i < 2 && *p == ':'; i++, p += 3)
		if (!isdigit((unsigned char)p[1]) || !isdigit((unsigned char)p[2]) || p[1] > '5')
			return NULL;
	return p;
}

/* A number lo..hi at *p, moving past it. */
static bool number(const char **p, int lo, int hi)
{
	int v = 0, n = 0;
	for (; isdigit((unsigned char)**p) && n < 4; n++)
		v = v * 10 + *(*p)++ - '0';
	return n > 0 && v >= lo && v <= hi;
}

/* A day clocks change: Mm.w.d, Jn or n. */
static const char *rule_date(const char *p)
{
	if (*p == 'M') {
		p++;
		if (!number(&p, 1, 12) || *p++ != '.' || !number(&p, 1, 5) || *p++ != '.' ||
		    !number(&p, 0, 6))
			return NULL;
	} else if (*p == 'J') {
		p++;
		if (!number(&p, 1, 365))
			return NULL;
	} else if (!number(&p, 0, 365)) {
		return NULL;
	}
	return p;
}

/* Is s a POSIX TZ rule: std offset [dst [offset] [,start[/time],end[/time]]]? */
static bool valid_rule(const char *s)
{
	const char *p;
	if (strlen(s) > MAX_RULE || !(p = rule_name(s)) || !(p = rule_time(p, 24)))
		return false;
	if (!*p)
		return true;
	if (!(p = rule_name(p)))
		return false;
	if (*p && *p != ',' && !(p = rule_time(p, 24)))
		return false;
	if (!*p)
		return true;
	for (int i = 0; i < 2; i++) {
		if (*p++ != ',' || !(p = rule_date(p)))
			return false;
		if (*p == '/' && !(p = rule_time(p + 1, 167)))
			return false;
	}
	return !*p;
}

/* ----------------------------------------------------- zone files */

/*
 * Read a zone file (at most MAX_ZONE bytes) into buf: its size, or -1
 * with errno set.  *rule gets its rule: the text's first line, or a
 * compiled file's last ("" if it has none).
 */
static ssize_t read_zone(const char *path, char *buf, char *rule)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	ssize_t n = 0, r;
	while (n < MAX_ZONE && (r = read(fd, buf + n, MAX_ZONE - n)) > 0)
		n += r;
	int e = errno;
	close(fd);
	if (r < 0)
		return errno = e, -1;
	if (n == MAX_ZONE)
		return errno = EFBIG, -1;

	const char *line = buf, *end = buf + n;
	if (n >= 44 && memcmp(buf, "TZif", 4) == 0) {
		if (end > buf && end[-1] == '\n')
			end--;
		for (line = end; line > buf && line[-1] != '\n'; line--)
			continue;
	} else {
		end = memchr(buf, '\n', n);
		if (!end)
			end = buf + n;
	}
	size_t len = end - line < MAX_RULE ? (size_t)(end - line) : MAX_RULE;
	memcpy(rule, line, len);
	rule[len] = '\0';
	return n;
}

/* ----------------------------------------------------- listing */

static char **zones;
static size_t nzones;
static const char *area;

static int add_zone(const char *path, const struct stat *st, int type, struct FTW *ftw)
{
	(void)st;
	(void)ftw;
	if (type != FTW_F)
		return 0;
	const char *name = path + sizeof(ZONEINFO);     /* (past the slash) */
	if (strncmp(name, area, strlen(area)) == 0) {
		char **z = realloc(zones, (nzones + 1) * sizeof(*z));
		if (!z || !(z[nzones] = strdup(path)))
			err(1, NULL);
		zones = z;
		nzones++;
	}
	return 0;
}

static int by_name(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

static int list(void)
{
	static char buf[MAX_ZONE];
	char rule[MAX_RULE + 1];
	if (nftw(ZONEINFO, add_zone, 8, FTW_PHYS) < 0)
		err(1, "%s", ZONEINFO);
	qsort(zones, nzones, sizeof(*zones), by_name);
	for (size_t i = 0; i < nzones; i++)
		if (read_zone(zones[i], buf, rule) >= 0)
			printf("%-31s %s\n", zones[i] + sizeof(ZONEINFO), rule);
	if (nzones == 0 && *area)
		errx(1, "%s: no such area", area);
	return 0;
}

/* ----------------------------------------------------- showing, setting */

static void show_time(void)
{
	char buf[64];
	time_t t = time(NULL);
	strftime(buf, sizeof(buf), "%a %b %e %H:%M:%S %Z %Y", localtime(&t));
	puts(buf);
}

static int show(void)
{
	static char buf[MAX_ZONE];
	char rule[MAX_RULE + 1];
	if (read_zone(LOCALTIME, buf, rule) < 0) {
		if (errno != ENOENT)
			err(1, LOCALTIME);
		strcpy(rule, "UTC0");           /* (none: UTC, as localtime(5) has it) */
	}
	puts(rule);
	show_time();
	return 0;
}

/* Replace /etc/localtime with the n bytes of buf. */
static void install(const char *buf, size_t n)
{
	const char *tmp = LOCALTIME ".new";
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		err(1, LOCALTIME);
	if (write(fd, buf, n) != (ssize_t)n || fsync(fd) < 0) {
		int e = errno;
		close(fd);
		unlink(tmp);
		errno = e;
		err(1, LOCALTIME);
	}
	close(fd);
	if (rename(tmp, LOCALTIME) < 0) {
		int e = errno;
		unlink(tmp);
		errno = e;
		err(1, LOCALTIME);
	}
}

static int set(const char *arg)
{
	static char buf[MAX_ZONE];
	char rule[MAX_RULE + 1], path[256];
	ssize_t n = -1;

	if (arg[0] == '/' || arg[0] == '.') {           /* a file */
		n = read_zone(arg, buf, rule);
		if (n < 0)
			err(1, "%s", arg);
		if (!valid_rule(rule))
			errx(1, "%s: not a time zone (no rule in it)", arg);
	} else if (!strstr(arg, "..") &&                /* a zone */
		   snprintf(path, sizeof(path), ZONEINFO "/%s", arg) < (int)sizeof(path) &&
		   (n = read_zone(path, buf, rule)) >= 0) {
		if (!valid_rule(rule))
			errx(1, "%s: a bad rule in %s", arg, path);
	} else if (valid_rule(arg)) {                   /* a rule */
		n = snprintf(buf, sizeof(buf), "%s\n", arg);
	} else {
		errx(1, "%s: neither a zone (tzset -l) nor a rule (localtime(5))", arg);
	}

	if (getuid() != 0)
		errx(1, "only root may set the time zone");
	install(buf, (size_t)n);

	/* The local time, by the new zone. */
	setenv("TZ", ":" LOCALTIME, 1);
	tzset();
	show_time();
	return 0;
}

int main(int argc, char **argv)
{
	int c;
	bool lflag = false;
	while ((c = getopt(argc, argv, "l")) != -1) {
		if (c != 'l')
			usage();
		lflag = true;
	}
	argc -= optind;
	argv += optind;
	if (argc > 1)
		usage();
	if (lflag) {
		area = argc ? argv[0] : "";
		return list();
	}
	return argc ? set(argv[0]) : show();
}
