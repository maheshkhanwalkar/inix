/*
 * printf format [arg...]: print the arguments as the format says.  The
 * shell's builtin is this too (bin/sh links it); main.c is the
 * program's main.
 *
 * The format's conversions are C's: %d %i %o %u %x %X %c %s %e %E %f
 * %F %g %G %a %A and %%, with flags, width and precision (* takes them
 * from an argument), and %b: an argument with backslash escapes.  The
 * format's own escapes are \\ \a \b \f \n \r \t \v \" \' and \NNN
 * (octal).  It is used again for arguments left over.  A number may be
 * 'c: the character's code.
 */
#include <ctype.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char **args;
static int nargs, next;
static int status;
static bool stop;               /* \c in a %b argument: no more output */

static const char *next_arg(void)
{
	return next < nargs ? args[next++] : NULL;
}

static void bad_number(const char *s, const char *end)
{
	fprintf(stderr, "printf: %s: %s\n", s, *end ? "not completely a number" : "out of range");
	status = 1;
}

static long long arg_signed(void)
{
	const char *s = next_arg();
	if (!s || !*s)
		return 0;
	if (*s == '\'' || *s == '"')
		return (unsigned char)s[1];
	char *end;
	errno = 0;
	long long v = strtoll(s, &end, 0);
	if (*end || errno)
		bad_number(s, end);
	return v;
}

static unsigned long long arg_unsigned(void)
{
	const char *s = next_arg();
	if (!s || !*s)
		return 0;
	if (*s == '\'' || *s == '"')
		return (unsigned char)s[1];
	char *end;
	errno = 0;
	unsigned long long v = *s == '-' ? (unsigned long long)strtoll(s, &end, 0)
					 : strtoull(s, &end, 0);
	if (*end || errno)
		bad_number(s, end);
	return v;
}

static double arg_double(void)
{
	const char *s = next_arg();
	if (!s || !*s)
		return 0;
	if (*s == '\'' || *s == '"')
		return (unsigned char)s[1];
	char *end;
	errno = 0;
	double v = strtod(s, &end);
	if (*end || errno)
		bad_number(s, end);
	return v;
}

/*
 * The escape at s (just past the backslash): its character in *c;
 * returns how many characters it took.  In %b, \0NNN is octal and \c
 * stops everything (*c = -1).
 */
static int escape(const char *s, int *c, bool in_b)
{
	int n = 0, v = 0;
	switch (*s) {
	case 'a': *c = '\a'; return 1;
	case 'b': *c = '\b'; return 1;
	case 'f': *c = '\f'; return 1;
	case 'n': *c = '\n'; return 1;
	case 'r': *c = '\r'; return 1;
	case 't': *c = '\t'; return 1;
	case 'v': *c = '\v'; return 1;
	case 'e': *c = '\033'; return 1;
	case '\\': *c = '\\'; return 1;
	case '"': *c = '"'; return 1;
	case '\'': *c = '\''; return 1;
	case 'c':
		if (in_b) {
			*c = -1;
			return 1;
		}
		break;
	}
	if (*s >= '0' && *s <= '7') {
		const char *p = s;
		if (in_b && *p == '0')
			p++;
		while (n < 3 && *p >= '0' && *p <= '7') {
			v = v * 8 + (*p++ - '0');
			n++;
		}
		*c = v & 0xff;
		return p - s;
	}
	*c = '\\';
	return 0;               /* (not an escape: the backslash stands) */
}

/* %b's argument, its escapes done, into a new string. */
static char *with_escapes(const char *s)
{
	char *out = malloc(strlen(s) + 1), *o = out;
	for (; *s; s++) {
		if (*s != '\\' || !s[1]) {
			*o++ = *s;
			continue;
		}
		int c;
		s += escape(s + 1, &c, true);
		if (c < 0) {
			stop = true;
			break;
		}
		*o++ = c;
	}
	*o = '\0';
	return out;
}

/* One pass through the format. */
static void format_once(const char *f)
{
	char spec[64];

	while (*f && !stop) {
		if (*f == '\\') {
			int c;
			int n = escape(f + 1, &c, false);
			putchar(c);
			f += 1 + n;
			continue;
		}
		if (*f != '%') {
			putchar(*f++);
			continue;
		}
		if (f[1] == '%') {
			putchar('%');
			f += 2;
			continue;
		}
		/* %[flags][width][.precision]conversion */
		const char *start = f++;
		int star[2], nstar = 0;
		f += strspn(f, "-+ #0");
		if (*f == '*') {
			star[nstar++] = (int)arg_signed();
			f++;
		} else {
			while (isdigit((unsigned char)*f))
				f++;
		}
		if (*f == '.') {
			f++;
			if (*f == '*') {
				star[nstar++] = (int)arg_signed();
				f++;
			} else {
				while (isdigit((unsigned char)*f))
					f++;
			}
		}
		char conv = *f;
		if (!conv || !strchr("diouxXcsbeEfFgGaA", conv)) {
			fprintf(stderr, "printf: %.*s: not a conversion\n", (int)(f - start + 1), start);
			status = 1;
			stop = true;
			return;
		}
		size_t len = f - start;
		if (len > sizeof(spec) - 4)
			len = sizeof(spec) - 4;
		memcpy(spec, start, len);
		f++;
#define PRINT(...) (nstar == 2 ? printf(spec, star[0], star[1], __VA_ARGS__) : \
		    nstar == 1 ? printf(spec, star[0], __VA_ARGS__) : printf(spec, __VA_ARGS__))
		switch (conv) {
		case 'd':
		case 'i':
			strcpy(spec + len, "lld");
			spec[len + 2] = conv;
			PRINT(arg_signed());
			break;
		case 'o':
		case 'u':
		case 'x':
		case 'X':
			strcpy(spec + len, "ll");
			spec[len + 2] = conv;
			spec[len + 3] = '\0';
			PRINT(arg_unsigned());
			break;
		case 'c': {
			const char *s = next_arg();
			spec[len] = 'c';
			spec[len + 1] = '\0';
			PRINT(s && *s ? *s : '\0');
			break;
		}
		case 's':
		case 'b': {
			const char *s = next_arg();
			char *t = conv == 'b' ? with_escapes(s ? s : "") : NULL;
			spec[len] = 's';
			spec[len + 1] = '\0';
			PRINT(t ? t : s ? s : "");
			free(t);
			break;
		}
		default:
			spec[len] = conv;
			spec[len + 1] = '\0';
			PRINT(arg_double());
			break;
		}
#undef PRINT
	}
}

int printf_main(int argc, char **argv)
{
	/* "--" ends the options, of which there are none: printf -- '-x'. */
	if (argc > 1 && strcmp(argv[1], "--") == 0) {
		argv++;
		argc--;
	}
	if (argc < 2) {
		fprintf(stderr, "usage: printf format [arg...]\n");
		return 2;
	}
	args = argv + 2;
	nargs = argc - 2;
	next = 0;
	status = 0;
	stop = false;
	do {
		int before = next;
		format_once(argv[1]);
		if (next == before)
			break;          /* (a format that takes none) */
	} while (next < nargs && !stop);
	fflush(stdout);
	return status;
}
