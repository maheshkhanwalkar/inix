/*
 * find: walk directory trees, and test and act on the files found.
 *
 *   find [-L] [path ...] [expression]
 *
 * POSIX's find.  The expression is evaluated for each file under the
 * paths ("." if none): its tests and actions, joined by -a (and, also
 * implied by putting them side by side), -o (or), ! (not) and grouped
 * by ( ), evaluated left to right as far as decides it.  Without an
 * action (-print, -print0, -exec), files it holds for are printed.
 *
 *   -name pat, -iname pat, -path pat   the last name (or the whole path)
 *                              matches the shell pattern
 *   -type c                    of kind f, d, l, c, b, p or s
 *   -newer file                modified after file was
 *   -mtime n, -mmin n          modified n days (minutes) ago: +n more,
 *                              -n fewer
 *   -size n[ckM]               n 512-byte blocks (bytes, KiB, MiB) big,
 *                              rounded up; +n, -n
 *   -perm [-]mode              the permissions are mode (octal), or
 *                              with -, include its bits
 *   -empty                     an empty file or directory
 *   -print, -print0            print the path (and a newline, a NUL)
 *   -exec cmd ... ;            run cmd, {} the path: true if it exits 0
 *   -exec cmd ... {} +         run cmd with as many paths as fit, at
 *                              the end of them
 *   -prune                     go no further down this directory
 *   -depth                     a directory's files before it
 *   -maxdepth n, -mindepth n   only files n levels or fewer (more)
 *                              below the paths
 *
 * Symbolic links are not followed, but with -L.
 */
#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fnmatch.h>
#include <limits.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/wait.h>

extern char **environ;

enum op {
	OP_AND, OP_OR, OP_NOT, OP_TRUE,
	OP_NAME, OP_PATH, OP_TYPE, OP_NEWER, OP_MTIME, OP_SIZE, OP_PERM, OP_EMPTY,
	OP_PRINT, OP_EXEC, OP_PRUNE,
};

struct node {
	enum op op;
	struct node *l, *r;     /* the operands (OP_NOT: l) */
	const char *pat;        /* -name, -path: the pattern */
	int flags;              /* -name: fnmatch's; -print: the terminator */
	mode_t mode;            /* -type, -perm */
	bool all;               /* -perm -mode */
	int cmp;                /* -mtime, -size: -1 fewer, 0 exactly, 1 more */
	long long n;            /* ... than n */
	long long unit;         /* -mtime, -size: seconds, bytes in one */
	struct timespec t;      /* -newer */
	char **argv;            /* -exec: the command, {} where the path goes */
	int argc;
	bool plus;              /* -exec ... {} +: the paths gathered */
	char **paths;
	int npaths;
	size_t bytes;
};

/* How many paths and bytes of them an -exec ... + runs a command with. */
#define EXEC_PATHS      512
#define EXEC_BYTES      (64 * 1024)

static char **args;
static int nargs, at;           /* the expression's arguments, and the next */
static struct node *pluses[16]; /* the -exec ... + to run at the end */
static int npluses;
static bool follow, depth_first, pruned;
static int maxdepth = INT_MAX, mindepth;
static time_t now;
static int status;

static void usage(void)
{
	fprintf(stderr, "usage: find [-L] [path ...] [expression]\n");
	exit(2);
}

static struct node *node(enum op op)
{
	struct node *n = calloc(1, sizeof(*n));
	if (!n)
		err(2, NULL);
	n->op = op;
	return n;
}

static const char *operand(const char *primary)
{
	if (at >= nargs)
		errx(2, "%s: needs an operand", primary);
	return args[at++];
}

/* A number with + (more than) or - (fewer), and its unit's suffix. */
static void number(struct node *n, const char *primary, const char *s)
{
	char *end;

	n->cmp = *s == '+' ? 1 : *s == '-' ? -1 : 0;
	s += n->cmp != 0;
	errno = 0;
	n->n = strtoll(s, &end, 10);
	if (errno || end == s)
		errx(2, "%s: %s: not a number", primary, s);
	if (n->op == OP_SIZE) {
		n->unit = *end == 'c' ? 1 : *end == 'k' ? 1024 : *end == 'M' ? 1024 * 1024 :
			  *end == '\0' ? 512 : 0;
		end += *end != '\0';
	}
	if (*end || !n->unit)
		errx(2, "%s: %s: not a number", primary, s);
}

static struct node *parse_or(void);

static struct node *primary(void)
{
	const char *p = args[at++];
	struct node *n;

	if (strcmp(p, "(") == 0) {
		n = parse_or();
		if (at >= nargs || strcmp(args[at], ")") != 0)
			errx(2, "( without )");
		at++;
		return n;
	}
	if (strcmp(p, "-name") == 0 || strcmp(p, "-iname") == 0 || strcmp(p, "-path") == 0) {
		n = node(p[1] == 'p' ? OP_PATH : OP_NAME);
		n->pat = operand(p);
		n->flags = p[1] == 'i' ? FNM_CASEFOLD : 0;
	} else if (strcmp(p, "-type") == 0) {
		const char *t = operand(p);
		static const char kinds[] = "fdlcbps";
		static const mode_t modes[] = { S_IFREG, S_IFDIR, S_IFLNK, S_IFCHR, S_IFBLK,
						S_IFIFO, S_IFSOCK };
		const char *k = t[0] && !t[1] ? strchr(kinds, t[0]) : NULL;
		if (!k)
			errx(2, "-type: %s: not one of f, d, l, c, b, p, s", t);
		n = node(OP_TYPE);
		n->mode = modes[k - kinds];
	} else if (strcmp(p, "-newer") == 0) {
		const char *f = operand(p);
		struct stat st;
		if ((follow ? stat : lstat)(f, &st) < 0)
			err(2, "%s", f);
		n = node(OP_NEWER);
		n->t = st.st_mtim;
	} else if (strcmp(p, "-mtime") == 0 || strcmp(p, "-mmin") == 0) {
		n = node(OP_MTIME);
		n->unit = p[2] == 't' ? 86400 : 60;
		number(n, p, operand(p));
	} else if (strcmp(p, "-size") == 0) {
		n = node(OP_SIZE);
		number(n, p, operand(p));
	} else if (strcmp(p, "-perm") == 0) {
		const char *m = operand(p);
		char *end;
		n = node(OP_PERM);
		n->all = *m == '-';
		n->mode = strtol(m + n->all, &end, 8);
		if (*end || end == m + n->all || n->mode > 07777)
			errx(2, "-perm: %s: not an octal mode", m);
	} else if (strcmp(p, "-empty") == 0) {
		n = node(OP_EMPTY);
	} else if (strcmp(p, "-print") == 0 || strcmp(p, "-print0") == 0) {
		n = node(OP_PRINT);
		n->flags = p[6] ? '\0' : '\n';
	} else if (strcmp(p, "-exec") == 0) {
		n = node(OP_EXEC);
		n->argv = &args[at];
		while (at < nargs && strcmp(args[at], ";") != 0 &&
		       !(strcmp(args[at], "+") == 0 && at > 0 && strcmp(args[at - 1], "{}") == 0))
			at++;
		if (at >= nargs || at == n->argv - args)
			errx(2, "-exec: no command, or no ; or {} + after it");
		n->argc = at - (n->argv - args);
		n->plus = args[at][0] == '+';
		args[at++] = NULL;      /* (ends the command's arguments) */
		if (n->plus) {
			if (--n->argc == 0)     /* (the {}, where the paths go) */
				errx(2, "-exec: no command before {} +");
			n->paths = malloc(EXEC_PATHS * sizeof(char *));
			if (!n->paths || npluses == (int)(sizeof(pluses) / sizeof(pluses[0])))
				errx(2, "-exec ... +: too many");
			pluses[npluses++] = n;
		}
	} else if (strcmp(p, "-prune") == 0) {
		n = node(OP_PRUNE);
	} else if (strcmp(p, "-depth") == 0) {
		depth_first = true;
		n = node(OP_TRUE);
	} else if (strcmp(p, "-maxdepth") == 0 || strcmp(p, "-mindepth") == 0) {
		const char *v = operand(p);
		char *end;
		long d = strtol(v, &end, 10);
		if (*end || end == v || d < 0)
			errx(2, "%s: %s: not a depth", p, v);
		*(p[2] == 'a' ? &maxdepth : &mindepth) = d;
		n = node(OP_TRUE);
	} else {
		errx(2, "%s: not a test or action", p);
	}
	return n;
}

static bool is(const char *a, const char *b)
{
	return at < nargs && (strcmp(args[at], a) == 0 || (b && strcmp(args[at], b) == 0));
}

static struct node *parse_not(void)
{
	if (at >= nargs)
		errx(2, "an operator without an operand");
	if (is("!", "-not")) {
		at++;
		struct node *n = node(OP_NOT);
		n->l = parse_not();
		return n;
	}
	return primary();
}

static struct node *parse_and(void)
{
	struct node *l = parse_not();

	while (at < nargs && !is(")", NULL) && !is("-o", "-or")) {
		if (is("-a", "-and"))
			at++;
		struct node *n = node(OP_AND);
		n->l = l;
		n->r = parse_not();
		l = n;
	}
	return l;
}

static struct node *parse_or(void)
{
	struct node *l = parse_and();

	while (is("-o", "-or")) {
		at++;
		struct node *n = node(OP_OR);
		n->l = l;
		n->r = parse_and();
		l = n;
	}
	return l;
}

/* Does the expression print or run anything itself? */
static bool acts(const struct node *n)
{
	return n && (n->op == OP_PRINT || n->op == OP_EXEC || acts(n->l) || acts(n->r));
}

/* Run argv, and wait for it: its exit status, or -1. */
static int run(char **argv)
{
	pid_t pid;
	int st, e;

	fflush(stdout);
	if ((e = posix_spawnp(&pid, argv[0], NULL, NULL, argv, environ)) != 0) {
		errno = e;
		warn("%s", argv[0]);
		return -1;
	}
	while (waitpid(pid, &st, 0) < 0)
		if (errno != EINTR)
			return -1;
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* -exec ... ;: the command, with each {} the path. */
static bool exec_one(struct node *n, const char *path)
{
	char *argv[n->argc + 1];

	for (int i = 0; i < n->argc; i++)
		argv[i] = strcmp(n->argv[i], "{}") == 0 ? (char *)path : n->argv[i];
	argv[n->argc] = NULL;
	return run(argv) == 0;
}

/* -exec ... {} +: the command with the paths gathered, if any. */
static void exec_plus(struct node *n)
{
	if (n->npaths == 0)
		return;
	char *argv[n->argc + n->npaths + 1];
	memcpy(argv, n->argv, n->argc * sizeof(char *));
	memcpy(argv + n->argc, n->paths, n->npaths * sizeof(char *));
	argv[n->argc + n->npaths] = NULL;
	if (run(argv) != 0)
		status = 1;
	for (int i = 0; i < n->npaths; i++)
		free(n->paths[i]);
	n->npaths = 0;
	n->bytes = 0;
}

static bool gather(struct node *n, const char *path)
{
	size_t len = strlen(path) + 1;

	if (n->npaths == EXEC_PATHS || n->bytes + len > EXEC_BYTES)
		exec_plus(n);
	if (!(n->paths[n->npaths] = strdup(path)))
		err(2, NULL);
	n->npaths++;
	n->bytes += len;
	return true;
}

static bool empty(const char *path, const struct stat *st)
{
	if (S_ISREG(st->st_mode))
		return st->st_size == 0;
	if (!S_ISDIR(st->st_mode))
		return false;
	DIR *d = opendir(path);
	struct dirent *e;
	bool none = true;
	while (d && none && (e = readdir(d)))
		none = strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0;
	if (d)
		closedir(d);
	return d && none;
}

static bool compare(const struct node *n, long long v)
{
	return n->cmp > 0 ? v > n->n : n->cmp < 0 ? v < n->n : v == n->n;
}

static bool eval(struct node *n, const char *path, const struct stat *st)
{
	const char *base;

	switch (n->op) {
	case OP_AND:
		return eval(n->l, path, st) && eval(n->r, path, st);
	case OP_OR:
		return eval(n->l, path, st) || eval(n->r, path, st);
	case OP_NOT:
		return !eval(n->l, path, st);
	case OP_TRUE:
		return true;
	case OP_NAME:
		base = strrchr(path, '/');
		base = base && base[1] ? base + 1 : path;
		return fnmatch(n->pat, base, n->flags) == 0;
	case OP_PATH:
		return fnmatch(n->pat, path, 0) == 0;
	case OP_TYPE:
		return (st->st_mode & S_IFMT) == n->mode;
	case OP_NEWER:
		return st->st_mtim.tv_sec > n->t.tv_sec ||
		       (st->st_mtim.tv_sec == n->t.tv_sec && st->st_mtim.tv_nsec > n->t.tv_nsec);
	case OP_MTIME:
		return compare(n, (now - st->st_mtime) / n->unit);
	case OP_SIZE:
		return compare(n, (st->st_size + n->unit - 1) / n->unit);
	case OP_PERM:
		return n->all ? (st->st_mode & n->mode) == n->mode : (st->st_mode & 07777) == n->mode;
	case OP_EMPTY:
		return empty(path, st);
	case OP_PRINT:
		fputs(path, stdout);
		putchar(n->flags);
		return true;
	case OP_EXEC:
		return n->plus ? gather(n, path) : exec_one(n, path);
	case OP_PRUNE:
		pruned = true;
		return true;
	}
	return false;
}

static struct node *expr;

static void walk(const char *path, int depth)
{
	struct stat st;

	if ((follow ? stat(path, &st) : -1) < 0 && lstat(path, &st) < 0) {
		warn("%s", path);
		status = 1;
		return;
	}
	pruned = false;
	if (!depth_first && depth >= mindepth)
		eval(expr, path, &st);
	if (!S_ISDIR(st.st_mode) || depth >= maxdepth || (pruned && !depth_first))
		return;
	DIR *d = opendir(path);
	if (!d) {
		warn("%s", path);
		status = 1;
		return;
	}
	struct dirent *e;
	while ((e = readdir(d))) {
		if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
			continue;
		char sub[PATH_MAX];
		size_t len = strlen(path);
		const char *sep = len && path[len - 1] == '/' ? "" : "/";
		if (snprintf(sub, sizeof(sub), "%s%s%s", path, sep, e->d_name) >= (int)sizeof(sub)) {
			warnx("%s%s%s: name too long", path, sep, e->d_name);
			status = 1;
			continue;
		}
		walk(sub, depth + 1);
	}
	closedir(d);
	if (depth_first && depth >= mindepth)
		eval(expr, path, &st);
}

int main(int argc, char **argv)
{
	int first = 1, npaths = 0;

	if (first < argc && strcmp(argv[first], "-L") == 0) {
		follow = true;
		first++;
	}
	while (first + npaths < argc && argv[first + npaths][0] != '-' &&
	       strcmp(argv[first + npaths], "!") != 0 && strcmp(argv[first + npaths], "(") != 0)
		npaths++;
	if (first + npaths < argc && strcmp(argv[first + npaths], "--help") == 0)
		usage();
	args = argv + first + npaths;
	nargs = argc - first - npaths;
	now = time(NULL);
	expr = nargs ? parse_or() : node(OP_TRUE);
	if (at < nargs)
		errx(2, "%s: unexpected", args[at]);
	if (!acts(expr)) {
		struct node *n = node(OP_AND);
		n->l = expr;
		n->r = node(OP_PRINT);
		n->r->flags = '\n';
		expr = n;
	}
	if (npaths == 0)
		walk(".", 0);
	for (int i = 0; i < npaths; i++)
		walk(argv[first + i], 0);
	for (int i = 0; i < npluses; i++)
		exec_plus(pluses[i]);
	fflush(stdout);
	return status;
}
