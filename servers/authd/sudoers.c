/*
 * /etc/sudoers, a small part of the usual format:
 *
 *	# who      host=(as whom)  commands
 *	root       ALL=(ALL) ALL
 *	%wheel     ALL=(ALL) ALL
 *	bob        ALL=(root) /sbin/shutdown, /sbin/mount /dev/sd*
 *	backup     ALL=(root) NOPASSWD: /bin/cat /root/log.*
 *
 * - who: a user, %group or ALL.
 * - host: ALL; Inix has no host names, so a line for any other host
 *   is not for us.
 * - as whom: users, %groups or ALL, separated by commas; with no
 *   parentheses, root.
 * - commands, separated by commas: ALL, or an absolute path with an
 *   optional pattern for the arguments.  No pattern: any arguments; ""
 *   none at all.  Paths and arguments are patterns as fnmatch(3) takes
 *   them (a * in the arguments also matches spaces), and a path ending
 *   in / stands for the programs in that directory.
 * - NOPASSWD: (and PASSWD: again) before a command: no password for it
 *   and those after it.  Likewise "(as whom)" may change between commands.
 *
 * '#' starts a comment, a backslash at the end of a line continues it.
 * The last rule that matches decides, as in sudo.  Aliases, Defaults and
 * the other tags are not supported: they are reported and passed over.
 */
#include <ctype.h>
#include <fnmatch.h>
#include <grp.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <syslog.h>
#include "sudoers.h"

#define SUDOERS_LINE 1024

/* One command of a rule, for each_rule() to hand on. */
typedef void item_fn(void *ctx, const char *runas, bool nopasswd, const char *command);

static int lineno;

static void complain(const char *what)
{
	syslog(LOG_ERR, "%s:%d: %s", SUDOERS, lineno, what);
}

bool in_group(const struct passwd *pw, const char *group)
{
	struct group *gr = getgrnam(group);
	if (!gr)
		return false;
	if (gr->gr_gid == pw->pw_gid)
		return true;
	for (char **m = gr->gr_mem; *m; m++)
		if (strcmp(*m, pw->pw_name) == 0)
			return true;
	return false;
}

/* Is the user one that 'name' (a user, %group or ALL) stands for? */
static bool is(const struct passwd *pw, const char *name)
{
	if (strcmp(name, "ALL") == 0)
		return true;
	if (name[0] == '%')
		return in_group(pw, name + 1);
	return strcmp(name, pw->pw_name) == 0;
}

static char *skip_space(char *s)
{
	while (isspace((unsigned char)*s))
		s++;
	return s;
}

static void trim_end(char *s)
{
	size_t n = strlen(s);
	while (n > 0 && isspace((unsigned char)s[n - 1]))
		s[--n] = '\0';
}

/*
 * The next logical line, without its comment: lines ending in a
 * backslash are joined to the next.  False at the end of the file.
 */
static bool read_line(FILE *f, char *buf, size_t len)
{
	size_t n = 0;

	buf[0] = '\0';
	for (;;) {
		if (!fgets(buf + n, len - n, f))
			return n > 0;
		lineno++;
		n += strlen(buf + n);
		if (n > 0 && buf[n - 1] == '\n')
			buf[--n] = '\0';
		if (n > 0 && buf[n - 1] == '\\' && n + 1 < len) {
			buf[--n] = ' ';
			n++;
			continue;
		}
		break;
	}
	for (char *s = buf; *s; s++) {
		if (*s == '#' && (s == buf || isspace((unsigned char)s[-1]))) {
			*s = '\0';
			break;
		}
	}
	return true;
}

/*
 * The commands of the rule 'spec' ("(as whom) TAGS: command, ..."),
 * each with the "as whom" and NOPASSWD that apply to it.
 */
static void each_item(char *spec, item_fn *fn, void *ctx)
{
	const char *runas = "root";
	bool nopasswd = false;
	char *s = spec;

	for (;;) {
		s = skip_space(s);
		if (*s == '(') {
			char *end = strchr(s, ')');
			if (!end) {
				complain("no ')'");
				return;
			}
			*end = '\0';
			runas = skip_space(s + 1);
			trim_end((char *)runas);
			s = skip_space(end + 1);
		}
		/* Tags: an upper case word and a colon. */
		for (;;) {
			char *t = s;
			while (isupper((unsigned char)*t))
				t++;
			if (t == s || *t != ':')
				break;
			*t = '\0';
			if (strcmp(s, "NOPASSWD") == 0)
				nopasswd = true;
			else if (strcmp(s, "PASSWD") == 0)
				nopasswd = false;
			else
				complain("unknown tag passed over");
			s = skip_space(t + 1);
		}
		char *comma = strchr(s, ',');
		if (comma)
			*comma = '\0';
		trim_end(s);
		if (*s)
			fn(ctx, runas, nopasswd, s);
		else
			complain("no command");
		if (!comma)
			return;
		s = comma + 1;
	}
}

/* Hand fn each command of each rule for user 'me', in the file's order. */
static void each_rule(const struct passwd *me, item_fn *fn, void *ctx)
{
	char line[SUDOERS_LINE];
	FILE *f = fopen(SUDOERS, "r");

	if (!f)
		return;                 /* no file: nobody but root */
	lineno = 0;
	while (read_line(f, line, sizeof(line))) {
		char *who = skip_space(line);
		if (!*who)
			continue;
		char *host = who + strcspn(who, " \t");
		if (*host)
			*host++ = '\0';
		host = skip_space(host);
		char *spec = strchr(host, '=');
		if (strcmp(who, "Defaults") == 0 || strstr(who, "_Alias")) {
			complain("not supported: passed over");
			continue;
		}
		if (!spec) {
			complain("expected who host=commands");
			continue;
		}
		*spec++ = '\0';
		trim_end(host);
		if (is(me, who) && strcmp(host, "ALL") == 0)
			each_item(spec, fn, ctx);
	}
	fclose(f);
}

/* ------------------------------------------------------------ checking */

struct check {
	const struct passwd *target;
	const char *path;
	char *const *argv;
	enum sudo_verdict verdict;
};

/* Does 'target' match the list of users "a, %b, ALL"? */
static bool runas_ok(const struct passwd *target, const char *list)
{
	char buf[SUDOERS_LINE];

	strlcpy(buf, list, sizeof(buf));
	for (char *s = strtok(buf, ","); s; s = strtok(NULL, ",")) {
		s = skip_space(s);
		trim_end(s);
		if (is(target, s))
			return true;
	}
	return false;
}

/* Does the program match a command "ALL", "/path [args]" or "/dir/"? */
static bool command_ok(const char *command, const char *path, char *const argv[])
{
	char spec[SUDOERS_LINE], args[SUDOERS_LINE];

	if (strcmp(command, "ALL") == 0)
		return true;
	strlcpy(spec, command, sizeof(spec));
	char *pattern = spec + strcspn(spec, " \t");
	if (*pattern)
		*pattern++ = '\0';
	pattern = skip_space(pattern);
	if (spec[0] != '/') {
		complain("a command is ALL or an absolute path");
		return false;
	}

	if (spec[strlen(spec) - 1] == '/') {    /* a directory's programs */
		size_t dir = strrchr(path, '/') + 1 - path;     /* with the '/' */
		if (dir >= sizeof(args))
			return false;
		memcpy(args, path, dir);
		args[dir] = '\0';
		return fnmatch(spec, args, FNM_PATHNAME) == 0;
	}
	if (fnmatch(spec, path, FNM_PATHNAME) != 0)
		return false;
	if (!*pattern)
		return true;                    /* any arguments */
	if (strcmp(pattern, "\"\"") == 0)
		return !argv[1];                /* none */

	/* The arguments as one string, against the pattern. */
	size_t len = 0;
	args[0] = '\0';
	for (char *const *a = argv + 1; *a; a++) {
		size_t k = strlen(*a);
		if (len + k + 2 > sizeof(args))
			return false;
		if (len)
			args[len++] = ' ';
		memcpy(args + len, *a, k + 1);
		len += k;
	}
	return fnmatch(pattern, args, 0) == 0;
}

static void check_item(void *ctx, const char *runas, bool nopasswd, const char *command)
{
	struct check *c = ctx;
	if (runas_ok(c->target, runas) && command_ok(command, c->path, c->argv))
		c->verdict = nopasswd ? SUDO_NOPASSWD : SUDO_PASSWD;    /* the last one counts */
}

enum sudo_verdict sudoers_check(const struct passwd *me, const struct passwd *target,
				const char *path, char *const argv[])
{
	struct check c = { target, path, argv, SUDO_DENY };
	each_rule(me, check_item, &c);
	return c.verdict;
}

/* ------------------------------------------------------------- listing */

struct list {
	char *out;
	size_t len, at;
};

static void list_item(void *ctx, const char *runas, bool nopasswd, const char *command)
{
	struct list *l = ctx;
	int n = snprintf(l->out + l->at, l->len - l->at, "    (%s) %s%s\n",
			 runas, nopasswd ? "NOPASSWD: " : "", command);
	if (n > 0)
		l->at += (size_t)n < l->len - l->at ? (size_t)n : l->len - l->at - 1;
}

size_t sudoers_list(const struct passwd *me, char *out, size_t len)
{
	struct list l = { out, len, 0 };
	out[0] = '\0';
	each_rule(me, list_item, &l);
	return l.at;
}
