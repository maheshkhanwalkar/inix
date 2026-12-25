/*
 * expr: evaluate an expression, each operand and operator an argument.
 *
 *   a | b      a if it is neither empty nor 0, else b
 *   a & b      a if neither is empty or 0, else 0
 *   a = b, a != b, a < b, a <= b, a > b, a >= b
 *              1 or 0; compared as integers if both are, else as strings
 *   a + b, a - b, a * b, a / b, a % b
 *              integer arithmetic
 *   a : re     how many characters the basic regular expression matches
 *              at a's start, or what its \( \) matched
 *   ( a )
 *
 * Prints the result; exits 0 if it is neither empty nor 0, 1 if it is,
 * 2 for a bad expression and 3 for other trouble.
 */
#include <errno.h>
#include <limits.h>
#include <regex.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char **args;
static int nargs, pos;

static void bad(const char *why)
{
	fprintf(stderr, "expr: %s\n", why);
	exit(2);
}

/* A value: its text, which may be an integer. */
static char *make(long long v)
{
	char buf[32];
	snprintf(buf, sizeof(buf), "%lld", v);
	return strdup(buf);
}

static bool integer(const char *s, long long *v)
{
	char *end;
	if (!*s)
		return false;
	errno = 0;
	*v = strtoll(s, &end, 10);
	return !*end && errno == 0;
}

static bool is_null(const char *s)
{
	long long v;
	return !*s || (integer(s, &v) && v == 0);
}

static bool next_is(const char *op)
{
	if (pos < nargs && strcmp(args[pos], op) == 0) {
		pos++;
		return true;
	}
	return false;
}

static char *or_expr(void);

static char *primary(void)
{
	if (pos >= nargs)
		bad("syntax error: an operand is missing");
	if (next_is("(")) {
		char *v = or_expr();
		if (!next_is(")"))
			bad("syntax error: ( without )");
		return v;
	}
	return strdup(args[pos++]);
}

static char *match_expr(void)
{
	char *a = primary();
	while (next_is(":")) {
		char *pattern = primary();
		regex_t re;
		regmatch_t m[2];
		if (regcomp(&re, pattern, 0) != 0)
			bad("bad regular expression");
		char *v;
		/* (Anchored at the start, as if the pattern began with ^.) */
		if (regexec(&re, a, 2, m, 0) == 0 && m[0].rm_so == 0) {
			if (re.re_nsub > 0)
				v = m[1].rm_so >= 0 ? strndup(a + m[1].rm_so, m[1].rm_eo - m[1].rm_so)
						    : strdup("");
			else
				v = make(m[0].rm_eo);
		} else {
			v = re.re_nsub > 0 ? strdup("") : make(0);
		}
		regfree(&re);
		free(a);
		free(pattern);
		a = v;
	}
	return a;
}

static long long number(const char *s)
{
	long long v;
	if (!integer(s, &v))
		bad("not an integer");
	return v;
}

static char *mul_expr(void)
{
	char *a = match_expr();
	for (;;) {
		int op = next_is("*") ? '*' : next_is("/") ? '/' : next_is("%") ? '%' : 0;
		if (!op)
			return a;
		char *b = match_expr();
		long long x = number(a), y = number(b), r;
		if (op != '*' && y == 0)
			bad("division by zero");
		if (op == '*') {
			if (__builtin_mul_overflow(x, y, &r))
				bad("overflow");
		} else if (x == LLONG_MIN && y == -1) {
			bad("overflow");
		} else {
			r = op == '/' ? x / y : x % y;
		}
		free(a);
		free(b);
		a = make(r);
	}
}

static char *add_expr(void)
{
	char *a = mul_expr();
	for (;;) {
		int op = next_is("+") ? '+' : next_is("-") ? '-' : 0;
		if (!op)
			return a;
		char *b = mul_expr();
		long long r;
		if (op == '+' ? __builtin_add_overflow(number(a), number(b), &r)
			      : __builtin_sub_overflow(number(a), number(b), &r))
			bad("overflow");
		free(a);
		free(b);
		a = make(r);
	}
}

static char *compare_expr(void)
{
	static const char *ops[] = { "=", "!=", "<", "<=", ">", ">=" };
	char *a = add_expr();
	for (;;) {
		int op = -1;
		for (int i = 0; i < 6 && op < 0; i++)
			if (next_is(ops[i]))
				op = i;
		if (op < 0)
			return a;
		char *b = add_expr();
		long long x, y;
		int c;
		if (integer(a, &x) && integer(b, &y))
			c = x < y ? -1 : x > y;
		else
			c = strcoll(a, b);
		bool r = op == 0 ? c == 0 : op == 1 ? c != 0 : op == 2 ? c < 0 :
			 op == 3 ? c <= 0 : op == 4 ? c > 0 : c >= 0;
		free(a);
		free(b);
		a = make(r);
	}
}

static char *and_expr(void)
{
	char *a = compare_expr();
	while (next_is("&")) {
		char *b = compare_expr();
		if (is_null(a) || is_null(b)) {
			free(a);
			a = make(0);
		}
		free(b);
	}
	return a;
}

static char *or_expr(void)
{
	char *a = and_expr();
	while (next_is("|")) {
		char *b = and_expr();
		if (is_null(a)) {
			free(a);
			a = b;
		} else {
			free(b);
		}
	}
	return a;
}

int main(int argc, char **argv)
{
	args = argv + 1;
	nargs = argc - 1;
	if (nargs > 0 && strcmp(args[0], "--") == 0) {
		args++;
		nargs--;
	}
	if (nargs == 0)
		bad("usage: expr expression");
	char *v = or_expr();
	if (pos < nargs)
		bad("syntax error: something after the expression");
	puts(v);
	return is_null(v);
}
