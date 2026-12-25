/*
 * test, [: check files, compare strings and numbers.  The shell's
 * builtins of the same names are this too (bin/sh links it); main.c is
 * the program's main.
 *
 * With up to four arguments the meaning goes by their number, as POSIX
 * has it; with more, ! binds tightest, then -a, then -o, and ( ) group.
 */
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

static char **args;
static int end;                 /* args[0..end) */
static bool failed;

static void error(const char *what, const char *arg)
{
	if (!failed)
		fprintf(stderr, "test: %s%s%s\n", arg ? arg : "", arg ? ": " : "", what);
	failed = true;
}

static bool is_unary(const char *s)
{
	return s[0] == '-' && s[1] && !s[2] && strchr("bcdefghLnprsStuwxzOG", s[1]);
}

static bool is_binary(const char *s)
{
	static const char *const ops[] = {
		"=", "==", "!=", "<", ">", "-eq", "-ne", "-lt", "-le", "-gt", "-ge",
		"-nt", "-ot", "-ef", "-a", "-o", NULL,
	};
	for (int i = 0; ops[i]; i++)
		if (strcmp(s, ops[i]) == 0)
			return true;
	return false;
}

static long long integer(const char *s)
{
	char *e;
	errno = 0;
	while (*s == ' ' || *s == '\t')
		s++;
	long long v = strtoll(s, &e, 10);
	while (*e == ' ' || *e == '\t')
		e++;
	if (!*s || *e || errno)
		error("an integer is needed", s);
	return v;
}

static bool unary(const char *op, const char *arg)
{
	struct stat st;
	char c = op[1];

	switch (c) {
	case 'n': return arg[0] != '\0';
	case 'z': return arg[0] == '\0';
	case 't': return isatty((int)integer(arg));
	case 'r': return access(arg, R_OK) == 0;
	case 'w': return access(arg, W_OK) == 0;
	case 'x': return access(arg, X_OK) == 0;
	case 'h':
	case 'L': return lstat(arg, &st) == 0 && S_ISLNK(st.st_mode);
	}
	if (stat(arg, &st) < 0)
		return false;
	switch (c) {
	case 'e': return true;
	case 'f': return S_ISREG(st.st_mode);
	case 'd': return S_ISDIR(st.st_mode);
	case 'b': return S_ISBLK(st.st_mode);
	case 'c': return S_ISCHR(st.st_mode);
	case 'p': return S_ISFIFO(st.st_mode);
	case 'S': return S_ISSOCK(st.st_mode);
	case 's': return st.st_size > 0;
	case 'g': return (st.st_mode & S_ISGID) != 0;
	case 'u': return (st.st_mode & S_ISUID) != 0;
	case 'O': return st.st_uid == geteuid();
	case 'G': return st.st_gid == getegid();
	}
	return false;
}

static bool binary(const char *a, const char *op, const char *b)
{
	struct stat sa, sb;
	if (!strcmp(op, "=") || !strcmp(op, "=="))
		return strcmp(a, b) == 0;
	if (!strcmp(op, "!="))
		return strcmp(a, b) != 0;
	if (!strcmp(op, "<"))
		return strcmp(a, b) < 0;
	if (!strcmp(op, ">"))
		return strcmp(a, b) > 0;
	if (!strcmp(op, "-a"))
		return *a && *b;
	if (!strcmp(op, "-o"))
		return *a || *b;
	if (op[1] == 'n' && op[2] == 't')
		return stat(a, &sa) == 0 && (stat(b, &sb) < 0 || sa.st_mtime > sb.st_mtime);
	if (op[1] == 'o' && op[2] == 't')
		return stat(b, &sb) == 0 && (stat(a, &sa) < 0 || sa.st_mtime < sb.st_mtime);
	if (!strcmp(op, "-ef"))
		return stat(a, &sa) == 0 && stat(b, &sb) == 0 && sa.st_dev == sb.st_dev &&
		       sa.st_ino == sb.st_ino;
	long long x = integer(a), y = integer(b);
	if (!strcmp(op, "-eq")) return x == y;
	if (!strcmp(op, "-ne")) return x != y;
	if (!strcmp(op, "-lt")) return x < y;
	if (!strcmp(op, "-le")) return x <= y;
	if (!strcmp(op, "-gt")) return x > y;
	return x >= y;
}

/* ------------------------------------------- many arguments: a grammar */

static int at;

static bool expr_or(void);

static bool primary(void)
{
	if (at >= end) {
		error("an argument is missing", NULL);
		return false;
	}
	const char *a = args[at];
	if (!strcmp(a, "(")) {
		at++;
		bool r = expr_or();
		if (at >= end || strcmp(args[at], ")") != 0)
			error("a ) is missing", NULL);
		else
			at++;
		return r;
	}
	if (at + 2 < end && is_binary(args[at + 1]) && strcmp(args[at + 1], "-a") &&
	    strcmp(args[at + 1], "-o")) {
		at += 3;
		return binary(a, args[at - 2], args[at - 1]);
	}
	if (is_unary(a) && at + 1 < end) {
		at += 2;
		return unary(a, args[at - 1]);
	}
	at++;
	return a[0] != '\0';
}

static bool expr_not(void)
{
	if (at < end && !strcmp(args[at], "!")) {
		at++;
		return !expr_not();
	}
	return primary();
}

static bool expr_and(void)
{
	bool r = expr_not();
	while (at < end && !strcmp(args[at], "-a")) {
		at++;
		r = expr_not() && r;
	}
	return r;
}

static bool expr_or(void)
{
	bool r = expr_and();
	while (at < end && !strcmp(args[at], "-o")) {
		at++;
		r = expr_and() || r;
	}
	return r;
}

/* args[i..i+n), by POSIX's rules for so many. */
static bool eval(int i, int n)
{
	char **a = args + i;
	switch (n) {
	case 0:
		return false;
	case 1:
		return a[0][0] != '\0';
	case 2:
		if (!strcmp(a[0], "!"))
			return !eval(i + 1, 1);
		if (is_unary(a[0]))
			return unary(a[0], a[1]);
		error("a unary operator is needed", a[0]);
		return false;
	case 3:
		if (is_binary(a[1]))
			return binary(a[0], a[1], a[2]);
		if (!strcmp(a[0], "!"))
			return !eval(i + 1, 2);
		if (!strcmp(a[0], "(") && !strcmp(a[2], ")"))
			return eval(i + 1, 1);
		error("a binary operator is needed", a[1]);
		return false;
	case 4:
		if (!strcmp(a[0], "!"))
			return !eval(i + 1, 3);
		if (!strcmp(a[0], "(") && !strcmp(a[3], ")"))
			return eval(i + 1, 2);
		/* fall through */
	default:
		at = i;
		bool r = expr_or();
		if (at < i + n)
			error("unexpected", args[at]);
		return r;
	}
}

/* 0 if the condition holds, 1 if not, 2 for an error. */
int test_main(int argc, char **argv)
{
	const char *name = strrchr(argv[0], '/') ? strrchr(argv[0], '/') + 1 : argv[0];
	if (!strcmp(name, "[")) {
		if (argc < 2 || strcmp(argv[argc - 1], "]") != 0) {
			fprintf(stderr, "[: a ] is missing\n");
			return 2;
		}
		argc--;
	}
	args = argv + 1;
	end = argc - 1;
	failed = false;
	bool r = eval(0, end);
	return failed ? 2 : !r;
}
