/*
 * grep: print lines matching a pattern.
 *
 *   grep [-vicn] pattern [file ...]
 *
 * Patterns are a subset of basic regular expressions: c (a character),
 * . (any), [abc] [a-z] [^...] (a set), x* (any number of x), ^ and $
 * (anchors), \c (c literally).  The matcher is the recursive one from
 * Kernighan and Pike's "The Practice of Programming", with sets added.
 */
#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

static bool opt_v, opt_i, opt_c, opt_n;

/* Length of the pattern element at p (a character, \c, . or a set). */
static int elem_len(const char *p)
{
	if (p[0] == '\\' && p[1])
		return 2;
	if (p[0] == '[') {
		const char *q = p + 1;
		if (*q == '^')
			q++;
		if (*q == ']')
			q++;
		while (*q && *q != ']')
			q++;
		return *q ? q - p + 1 : 1;
	}
	return 1;
}

static bool same(char a, char b)
{
	return opt_i ? tolower((unsigned char)a) == tolower((unsigned char)b) : a == b;
}

/* Does the element at p (of length n) match character c? */
static bool elem_match(const char *p, int n, char c)
{
	if (n == 2 && p[0] == '\\')
		return same(p[1], c);
	if (p[0] == '[' && n > 1) {
		const char *q = p + 1, *end = p + n - 1;
		bool neg = *q == '^', in = false;
		if (neg)
			q++;
		for (; q < end; q++) {
			if (q + 2 < end && q[1] == '-') {
				char lo = q[0], hi = q[2];
				char cc = opt_i ? tolower((unsigned char)c) : c;
				if ((c >= lo && c <= hi) || (opt_i && cc >= tolower(lo) && cc <= tolower(hi)))
					in = true;
				q += 2;
			} else if (same(*q, c)) {
				in = true;
			}
		}
		return in != neg;
	}
	return p[0] == '.' ? true : same(p[0], c);
}

static bool match_here(const char *re, const char *text);

/* elem* followed by re: try the longest run first. */
static bool match_star(const char *elem, int n, const char *re, const char *text)
{
	const char *t = text;
	while (*t && elem_match(elem, n, *t))
		t++;
	do {
		if (match_here(re, t))
			return true;
	} while (t-- > text);
	return false;
}

static bool match_here(const char *re, const char *text)
{
	if (re[0] == '\0')
		return true;
	if (re[0] == '$' && re[1] == '\0')
		return *text == '\0';
	int n = elem_len(re);
	if (re[n] == '*')
		return match_star(re, n, re + n + 1, text);
	if (*text && elem_match(re, n, *text))
		return match_here(re + n, text + 1);
	return false;
}

static bool match(const char *re, const char *text)
{
	if (re[0] == '^')
		return match_here(re + 1, text);
	do {
		if (match_here(re, text))
			return true;
	} while (*text++);
	return false;
}

/* Returns the number of selected lines. */
static long grep(const char *re, FILE *f, const char *name)
{
	char line[4096];
	long count = 0, lineno = 0;

	while (fgets(line, sizeof(line), f)) {
		lineno++;
		line[strcspn(line, "\n")] = '\0';
		if (match(re, line) == opt_v)
			continue;
		count++;
		if (opt_c)
			continue;
		if (name)
			printf("%s:", name);
		if (opt_n)
			printf("%ld:", lineno);
		puts(line);
	}
	if (opt_c) {
		if (name)
			printf("%s:", name);
		printf("%ld\n", count);
	}
	return count;
}

int main(int argc, char **argv)
{
	int i = 1;
	for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
		for (const char *o = argv[i] + 1; *o; o++) {
			switch (*o) {
			case 'v': opt_v = true; break;
			case 'i': opt_i = true; break;
			case 'c': opt_c = true; break;
			case 'n': opt_n = true; break;
			default:
				fprintf(stderr, "usage: grep [-vicn] pattern [file ...]\n");
				return 2;
			}
		}
	}
	if (i == argc) {
		fprintf(stderr, "usage: grep [-vicn] pattern [file ...]\n");
		return 2;
	}
	const char *re = argv[i++];
	long found = 0;
	int status = 0;
	if (i == argc)
		found = grep(re, stdin, NULL);
	for (int first = i; i < argc; i++) {
		FILE *f = fopen(argv[i], "r");
		if (!f) {
			perror(argv[i]);
			status = 2;
			continue;
		}
		found += grep(re, f, argc - first > 1 ? argv[i] : NULL);
		fclose(f);
	}
	return status ? status : found ? 0 : 1;
}
