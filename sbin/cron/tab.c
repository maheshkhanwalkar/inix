/*
 * Crontabs (crontab(5)), as POSIX and Vixie cron have them: each line a
 * job, "minute hour day-of-month month day-of-week command" (a system
 * crontab has a user before the command), or @reboot, @hourly, ...
 * instead of the five fields; or NAME=value, for the jobs after it; or
 * a comment.  A field is "*" or a list of numbers and ranges, each with
 * a /step if wanted; months and days of the week may be named (jan,
 * sun), and Sunday is 0 or 7.  In the command, a % ends it: what
 * follows is its standard input, each further % a newline (\% is %).
 */
#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "cron.h"

static const char *const months[] = { "jan", "feb", "mar", "apr", "may", "jun",
				      "jul", "aug", "sep", "oct", "nov", "dec" };
static const char *const days[] = { "sun", "mon", "tue", "wed", "thu", "fri", "sat" };

static const struct {
	const char *name;
	const char *fields;
} shortcuts[] = {
	{ "@yearly", "0 0 1 1 *" }, { "@annually", "0 0 1 1 *" }, { "@monthly", "0 0 1 * *" },
	{ "@weekly", "0 0 * * 0" }, { "@daily", "0 0 * * *" }, { "@midnight", "0 0 * * *" },
	{ "@hourly", "0 * * * *" },
};

/* A number, or a name of names[0..n) (as first + its index), at *s. */
static bool number(const char **s, int first, const char *const *names, int n, int *v)
{
	if (isdigit((unsigned char)**s)) {
		char *end;
		long l = strtol(*s, &end, 10);
		if (l > 1000)
			return false;
		*v = (int)l;
		*s = end;
		return true;
	}
	for (int i = 0; names && i < n; i++) {
		if (strncasecmp(*s, names[i], 3) == 0) {
			*v = first + i;
			*s += 3;
			return true;
		}
	}
	return false;
}

/* A field of values lo..hi into *bits; *any if it was "*". */
static bool field(const char *s, int lo, int hi, const char *const *names, int nnames,
		  uint64_t *bits, bool *any)
{
	*bits = 0;
	*any = strcmp(s, "*") == 0;
	for (;;) {
		int a, b, step = 1;
		if (*s == '*') {
			a = lo;
			b = hi;
			s++;
		} else {
			if (!number(&s, lo, names, nnames, &a))
				return false;
			b = a;
			if (*s == '-') {
				s++;
				if (!number(&s, lo, names, nnames, &b))
					return false;
			}
		}
		if (*s == '/') {
			s++;
			if (!number(&s, 0, NULL, 0, &step) || step < 1)
				return false;
		}
		if (a < lo || b > hi || a > b)
			return false;
		for (int v = a; v <= b; v += step)
			*bits |= 1ull << v;
		if (*s == '\0')
			return true;
		if (*s++ != ',')
			return false;
	}
}

/* The next blank-separated word of *s, ended in place; NULL if none. */
static char *word(char **s)
{
	char *w = *s + strspn(*s, " \t");
	if (!*w)
		return NULL;
	char *end = w + strcspn(w, " \t");
	*s = *end ? end + 1 : end;
	*end = '\0';
	return w;
}

/* The five fields of j from the words in f[]. */
static bool fields(char *const f[5], struct job *j)
{
	uint64_t b;
	if (!field(f[0], 0, 59, NULL, 0, &j->minute, &(bool){ 0 }))
		return false;
	if (!field(f[1], 0, 23, NULL, 0, &b, &(bool){ 0 }))
		return false;
	j->hour = (uint32_t)b;
	if (!field(f[2], 1, 31, NULL, 0, &b, &j->mday_any))
		return false;
	j->mday = (uint32_t)b;
	if (!field(f[3], 1, 12, months, 12, &b, &(bool){ 0 }))
		return false;
	j->month = (uint16_t)b;
	if (!field(f[4], 0, 7, days, 7, &b, &j->wday_any))
		return false;
	j->wday = (uint8_t)((b | b >> 7) & 0x7f);      /* (Sunday as 7 too) */
	j->often = f[0][0] == '*' || f[1][0] == '*';
	return true;
}

/* Split the command at its first unescaped %: the rest is its input. */
static bool command(struct job *j, const char *s)
{
	size_t n = strlen(s);
	char *cmd = malloc(n + 1), *in = NULL, *out = cmd;
	if (!cmd)
		return false;
	for (; *s; s++) {
		if (*s == '\\' && s[1] == '%') {
			*out++ = *++s;
		} else if (*s == '%' && !in) {
			*out++ = '\0';
			in = out;
		} else {
			*out++ = *s == '%' ? '\n' : *s;
		}
	}
	*out = '\0';
	j->command = cmd;
	if (in) {
		size_t len = strlen(in);
		j->input = malloc(len + 2);
		if (!j->input)
			return false;
		memcpy(j->input, in, len);
		strcpy(j->input + len, "\n");
	}
	return true;
}

void tab_free(struct job *list)
{
	while (list) {
		struct job *next = list->next;
		free(list->command);
		free(list->input);
		for (int i = 0; list->env[i]; i++)
			free(list->env[i]);
		free(list);
		list = next;
	}
}

int tab_parse(const char *text, const char *user, bool system, struct job **list)
{
	char *env[MAX_ENV];
	int nenv = 0, lineno = 0, bad = 0;
	struct job *jobs = NULL, **tail = &jobs;

	while (*text && !bad) {
		size_t n = strcspn(text, "\n");
		char line[1024], *s = line, *f[5];
		lineno++;
		if (n >= sizeof(line)) {
			bad = lineno;
			break;
		}
		memcpy(line, text, n);
		line[n] = '\0';
		text += n + (text[n] == '\n');

		s += strspn(s, " \t");
		if (*s == '#' || *s == '\0')
			continue;

		/* NAME=value, before any blank */
		char *eq = strchr(s, '=');
		if (eq && eq > s && strcspn(s, " \t") > (size_t)(eq - s)) {
			if (nenv == MAX_ENV || !(env[nenv] = strdup(s)))
				bad = lineno;
			else
				nenv++;
			continue;
		}

		struct job *j = calloc(1, sizeof(*j));
		if (!j) {
			bad = lineno;
			break;
		}
		*tail = j;
		tail = &j->next;
		char spec[32];
		if (*s == '@') {
			char *name = word(&s);
			if (strcmp(name, "@reboot") == 0) {
				j->reboot = true;
				name = NULL;
			}
			for (size_t i = 0; name && i < sizeof(shortcuts) / sizeof(shortcuts[0]); i++)
				if (strcmp(name, shortcuts[i].name) == 0)
					name = strcpy(spec, shortcuts[i].fields);
			if (name && name != spec) {
				bad = lineno;
				break;
			}
			char *p = spec;
			for (int i = 0; name && i < 5; i++)
				f[i] = word(&p);
			if (name && !fields(f, j)) {
				bad = lineno;
				break;
			}
		} else {
			for (int i = 0; i < 5; i++)
				if (!(f[i] = word(&s)))
					break;
			if (!f[4] || !fields(f, j)) {
				bad = lineno;
				break;
			}
		}
		const char *who = system ? word(&s) : user;
		s += strspn(s, " \t");
		if (!who || strlen(who) >= sizeof(j->user) || !*s || !command(j, s)) {
			bad = lineno;
			break;
		}
		strcpy(j->user, who);
		for (int i = 0; i < nenv; i++)
			if (!(j->env[i] = strdup(env[i])))
				bad = lineno;
	}
	for (int i = 0; i < nenv; i++)
		free(env[i]);
	if (bad) {
		tab_free(jobs);
		jobs = NULL;
	}
	*list = jobs;
	return bad;
}

/*
 * Due at tm: when both days are given (neither is "*"), either will
 * do, as POSIX has it.
 */
bool job_due(const struct job *j, const struct tm *tm)
{
	if (j->reboot || !(j->minute >> tm->tm_min & 1) || !(j->hour >> tm->tm_hour & 1) ||
	    !(j->month >> (tm->tm_mon + 1) & 1))
		return false;
	bool mday = j->mday >> tm->tm_mday & 1, wday = j->wday >> tm->tm_wday & 1;
	if (j->mday_any || j->wday_any)
		return mday && wday;
	return mday || wday;
}
