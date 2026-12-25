/*
 * $((expr)): integer arithmetic, as C has it, on longs.
 *
 * Operators, lowest first: = += -= *= /= %= <<= >>= &= ^= |=; ?:; ||;
 * &&; |; ^; &; == !=; < <= > >=; << >>; + -; * / %; unary + - ! ~,
 * ++ and -- before or after a name.  Numbers are decimal, 0x hex or 0
 * octal; a name is a variable, whose value is read as a number (unset
 * or empty: 0).  && || ?: do not evaluate (nor assign in) the side not
 * taken.
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sh.h"

struct ar {
	const char *s;
	bool err;
	int noeval;             /* inside a side not taken */
};

static long assignment(struct ar *a);

static void blanks(struct ar *a)
{
	while (isspace((unsigned char)*a->s))
		a->s++;
}

static void error(struct ar *a, const char *msg)
{
	if (!a->err)
		fprintf(stderr, "sh: arithmetic: %s\n", msg);
	a->err = true;
}

/* Is the next operator op (the longest one there, so "<" is not "<<")? */
static bool next_is(struct ar *a, const char *op)
{
	static const char *const ops[] = {
		"<<=", ">>=", "&&", "||", "==", "!=", "<=", ">=", "<<", ">>", "+=", "-=",
		"*=", "/=", "%=", "&=", "^=", "|=", "++", "--", "+", "-", "*", "/", "%",
		"<", ">", "&", "|", "^", "!", "~", "?", ":", "=", "(", ")", NULL,
	};
	blanks(a);
	for (int i = 0; ops[i]; i++) {
		size_t n = strlen(ops[i]);
		if (strncmp(a->s, ops[i], n) == 0) {
			if (strcmp(ops[i], op) != 0)
				return false;
			a->s += n;
			return true;
		}
	}
	return false;
}

static long value_of(struct ar *a, const char *name)
{
	const char *v = var_get(name);
	if (!v || !*v) {
		if (!v && opt_nounset && !a->noeval)
			error(a, "variable not set");
		return 0;
	}
	char *end;
	long n = strtol(v, &end, 0);
	while (isspace((unsigned char)*end))
		end++;
	if (*end)
		error(a, "a variable's value is not a number");
	return n;
}

static void store(struct ar *a, const char *name, long v)
{
	char buf[32];
	if (a->noeval)
		return;
	snprintf(buf, sizeof(buf), "%ld", v);
	if (!var_set(name, buf))
		a->err = true;
}

static bool read_name(struct ar *a, char *name, size_t size)
{
	blanks(a);
	size_t n = 0;
	if (!(isalpha((unsigned char)*a->s) || *a->s == '_'))
		return false;
	while ((isalnum((unsigned char)*a->s) || *a->s == '_') && n < size - 1)
		name[n++] = *a->s++;
	name[n] = '\0';
	return true;
}

static long primary(struct ar *a)
{
	char name[64];
	blanks(a);
	if (*a->s == '(') {
		a->s++;
		long v = assignment(a);
		blanks(a);
		if (*a->s != ')')
			error(a, "missing )");
		else
			a->s++;
		return v;
	}
	if (isdigit((unsigned char)*a->s)) {
		char *end;
		long v = strtol(a->s, &end, 0);
		if (isalnum((unsigned char)*end) || *end == '_')
			error(a, "bad number");
		a->s = end;
		return v;
	}
	if (read_name(a, name, sizeof(name))) {
		long v = value_of(a, name);
		blanks(a);
		if (strncmp(a->s, "++", 2) == 0 || strncmp(a->s, "--", 2) == 0) {
			store(a, name, v + (*a->s == '+' ? 1 : -1));
			a->s += 2;
		}
		return v;
	}
	error(a, *a->s ? "syntax error" : "missing operand");
	return 0;
}

static long unary(struct ar *a)
{
	blanks(a);
	if (strncmp(a->s, "++", 2) == 0 || strncmp(a->s, "--", 2) == 0) {
		int d = *a->s == '+' ? 1 : -1;
		char name[64];
		a->s += 2;
		if (!read_name(a, name, sizeof(name))) {
			error(a, "++ or -- needs a variable");
			return 0;
		}
		long v = value_of(a, name) + d;
		store(a, name, v);
		return v;
	}
	switch (*a->s) {
	case '+': a->s++; return unary(a);
	case '-': a->s++; return -unary(a);
	case '!': a->s++; return !unary(a);
	case '~': a->s++; return ~unary(a);
	}
	return primary(a);
}

static long multiplicative(struct ar *a)
{
	long v = unary(a);
	for (;;) {
		int op = next_is(a, "*") ? '*' : next_is(a, "/") ? '/' : next_is(a, "%") ? '%' : 0;
		if (!op)
			return v;
		long r = unary(a);
		if (op == '*') {
			v *= r;
		} else if (r == 0) {
			if (!a->noeval)
				error(a, "division by zero");
			v = 0;
		} else if (r == -1) {
			v = op == '/' ? -v : 0;         /* (LONG_MIN / -1 would trap) */
		} else {
			v = op == '/' ? v / r : v % r;
		}
	}
}

static long additive(struct ar *a)
{
	long v = multiplicative(a);
	for (;;) {
		if (next_is(a, "+"))
			v += multiplicative(a);
		else if (next_is(a, "-"))
			v -= multiplicative(a);
		else
			return v;
	}
}

static long shift(struct ar *a)
{
	long v = additive(a);
	for (;;) {
		if (next_is(a, "<<"))
			v = (long)((unsigned long)v << (additive(a) & 63));
		else if (next_is(a, ">>"))
			v >>= additive(a) & 63;
		else
			return v;
	}
}

static long relational(struct ar *a)
{
	long v = shift(a);
	for (;;) {
		if (next_is(a, "<="))
			v = v <= shift(a);
		else if (next_is(a, ">="))
			v = v >= shift(a);
		else if (next_is(a, "<"))
			v = v < shift(a);
		else if (next_is(a, ">"))
			v = v > shift(a);
		else
			return v;
	}
}

static long equality(struct ar *a)
{
	long v = relational(a);
	for (;;) {
		if (next_is(a, "=="))
			v = v == relational(a);
		else if (next_is(a, "!="))
			v = v != relational(a);
		else
			return v;
	}
}

static long bit_and(struct ar *a)
{
	long v = equality(a);
	while (next_is(a, "&"))
		v &= equality(a);
	return v;
}

static long bit_xor(struct ar *a)
{
	long v = bit_and(a);
	while (next_is(a, "^"))
		v ^= bit_and(a);
	return v;
}

static long bit_or(struct ar *a)
{
	long v = bit_xor(a);
	while (next_is(a, "|"))
		v |= bit_xor(a);
	return v;
}

static long logical_and(struct ar *a)
{
	long v = bit_or(a);
	while (next_is(a, "&&")) {
		a->noeval += !v;
		long r = bit_or(a);
		a->noeval -= !v;
		v = v && r;
	}
	return v;
}

static long logical_or(struct ar *a)
{
	long v = logical_and(a);
	while (next_is(a, "||")) {
		a->noeval += !!v;
		long r = logical_and(a);
		a->noeval -= !!v;
		v = v || r;
	}
	return v;
}

static long conditional(struct ar *a)
{
	long v = logical_or(a);
	if (!next_is(a, "?"))
		return v;
	a->noeval += !v;
	long x = assignment(a);
	a->noeval -= !v;
	if (!next_is(a, ":")) {
		error(a, "missing : after ?");
		return 0;
	}
	a->noeval += !!v;
	long y = conditional(a);
	a->noeval -= !!v;
	return v ? x : y;
}

static long assignment(struct ar *a)
{
	static const char *const ops[] = {
		"=", "+=", "-=", "*=", "/=", "%=", "<<=", ">>=", "&=", "^=", "|=", NULL,
	};
	const char *save = a->s;
	char name[64];
	if (read_name(a, name, sizeof(name))) {
		blanks(a);
		for (int i = 0; ops[i]; i++) {
			size_t n = strlen(ops[i]);
			if (strncmp(a->s, ops[i], n) != 0 || (n == 1 && a->s[1] == '='))
				continue;
			a->s += n;
			long r = assignment(a), v = r;
			if (i > 0) {
				long old = value_of(a, name);
				switch (ops[i][0]) {
				case '+': v = old + r; break;
				case '-': v = old - r; break;
				case '*': v = old * r; break;
				case '/':
				case '%':
					if (r == 0) {
						if (!a->noeval)
							error(a, "division by zero");
						v = 0;
					} else if (r == -1) {
						v = ops[i][0] == '/' ? -old : 0;
					} else {
						v = ops[i][0] == '/' ? old / r : old % r;
					}
					break;
				case '<': v = (long)((unsigned long)old << (r & 63)); break;
				case '>': v = old >> (r & 63); break;
				case '&': v = old & r; break;
				case '^': v = old ^ r; break;
				case '|': v = old | r; break;
				}
			}
			store(a, name, v);
			return v;
		}
	}
	a->s = save;
	return conditional(a);
}

/* Evaluate an expression (already expanded); false after an error. */
bool arith_eval(const char *expr, long *result)
{
	struct ar a = { .s = expr };
	blanks(&a);
	if (!*a.s) {
		*result = 0;
		return true;
	}
	*result = assignment(&a);
	blanks(&a);
	if (*a.s && !a.err)
		error(&a, "syntax error");
	return !a.err;
}
