/*
 * tr: translate or delete characters (bytes).
 *
 *   tr [-cs] set1 set2       each byte of set1 becomes set2's at that place
 *   tr -d [-cs] set1 [set2]  delete set1's bytes (then squeeze set2's)
 *   tr -s set1               squeeze runs of set1's bytes to one
 *
 * Sets have ranges (a-z), escapes (\n \t \\ \NNN), classes ([:alpha:]
 * [:digit:] [:alnum:] [:upper:] [:lower:] [:space:] [:blank:] [:punct:]
 * [:print:] [:graph:] [:cntrl:] [:xdigit:]), and [c*n] (c n times, or
 * as many as set1 needs with no n).  A set2 shorter than set1 is made
 * longer with its last byte.  -c: the bytes not in set1, in order.
 */
#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct set {
	unsigned char c[4096];
	int n;
	int fill_at;            /* where a [c*] goes in set2, or -1 */
	unsigned char fill;
};

static void die(const char *msg, const char *arg)
{
	fprintf(stderr, "tr: %s%s\n", msg, arg);
	exit(1);
}

static void add(struct set *s, int c)
{
	if (s->n == (int)sizeof(s->c))
		die("set too long", "");
	s->c[s->n++] = c;
}

/* A byte of a set at *p, escapes and all. */
static int one(const char **p)
{
	const char *s = *p;
	int c = (unsigned char)*s++;
	if (c == '\\' && *s) {
		c = (unsigned char)*s++;
		switch (c) {
		case 'n': c = '\n'; break;
		case 't': c = '\t'; break;
		case 'r': c = '\r'; break;
		case 'a': c = '\a'; break;
		case 'b': c = '\b'; break;
		case 'f': c = '\f'; break;
		case 'v': c = '\v'; break;
		default:
			if (c >= '0' && c <= '7') {
				c -= '0';
				for (int i = 0; i < 2 && *s >= '0' && *s <= '7'; i++)
					c = c * 8 + *s++ - '0';
			}
		}
	}
	*p = s;
	return c;
}

static const struct { const char *name; int (*is)(int); } classes[] = {
	{ "alpha", isalpha }, { "digit", isdigit }, { "alnum", isalnum },
	{ "upper", isupper }, { "lower", islower }, { "space", isspace },
	{ "blank", isblank }, { "punct", ispunct }, { "print", isprint },
	{ "graph", isgraph }, { "cntrl", iscntrl }, { "xdigit", isxdigit },
};

static void parse(struct set *set, const char *s, bool second)
{
	set->n = 0;
	set->fill_at = -1;
	while (*s) {
		if (s[0] == '[' && s[1] == ':') {
			const char *end = strstr(s + 2, ":]");
			size_t len = end ? (size_t)(end - s - 2) : 0;
			size_t i;
			for (i = 0; end && i < sizeof(classes) / sizeof(classes[0]); i++)
				if (strlen(classes[i].name) == len && !strncmp(s + 2, classes[i].name, len))
					break;
			if (!end || i == sizeof(classes) / sizeof(classes[0]))
				die("no such class: ", s);
			for (int c = 0; c < 256; c++)
				if (classes[i].is(c))
					add(set, c);
			s = end + 2;
			continue;
		}
		if (s[0] == '[' && s[1] && s[2] == '*') {
			const char *p = s + 1;
			int c = one(&p);
			if (*p == '*') {
				char *end;
				long n = strtol(p + 1, &end, 10);
				if (*end == ']') {
					if (n == 0 && second) {
						set->fill_at = set->n;
						set->fill = c;
					}
					for (long k = 0; k < n; k++)
						add(set, c);
					s = end + 1;
					continue;
				}
			}
		}
		int c = one(&s);
		if (*s == '-' && s[1]) {
			s++;
			int to = one(&s);
			if (to < c)
				die("range backwards", "");
			for (; c <= to; c++)
				add(set, c);
			continue;
		}
		add(set, c);
	}
}

int main(int argc, char **argv)
{
	bool complement = false, del = false, squeeze = false;
	int opt;

	while ((opt = getopt(argc, argv, "cCds")) != -1) {
		switch (opt) {
		case 'c': case 'C': complement = true; break;
		case 'd': del = true; break;
		case 's': squeeze = true; break;
		default: goto usage;
		}
	}
	int nsets = argc - optind;
	if (nsets < 1 || nsets > 2 || (!del && !squeeze && nsets != 2) || (del && !squeeze && nsets != 1))
		goto usage;

	static struct set s1, s2;
	parse(&s1, argv[optind], false);
	if (nsets == 2)
		parse(&s2, argv[optind + 1], true);
	if (complement) {
		bool in[256] = { false };
		for (int i = 0; i < s1.n; i++)
			in[s1.c[i]] = true;
		s1.n = 0;
		for (int c = 0; c < 256; c++)
			if (!in[c])
				add(&s1, c);
	}

	/* What each byte becomes (or -1: deleted), and which are squeezed. */
	int map[256];
	bool squeezed[256] = { false };
	for (int c = 0; c < 256; c++)
		map[c] = c;
	if (del) {
		for (int i = 0; i < s1.n; i++)
			map[s1.c[i]] = -1;
		if (squeeze)
			for (int i = 0; i < s2.n; i++)
				squeezed[s2.c[i]] = true;
	} else if (nsets == 2) {
		if (s2.fill_at >= 0 && s2.n < s1.n) {
			/* [c*]: as many as make set2 as long as set1. */
			int more = s1.n - s2.n;
			memmove(s2.c + s2.fill_at + more, s2.c + s2.fill_at, s2.n - s2.fill_at);
			memset(s2.c + s2.fill_at, s2.fill, more);
			s2.n += more;
		}
		if (s2.n == 0)
			die("set2 is empty", "");
		for (int i = 0; i < s1.n; i++)
			map[s1.c[i]] = s2.c[i < s2.n ? i : s2.n - 1];
		if (squeeze)
			for (int i = 0; i < s2.n; i++)
				squeezed[s2.c[i]] = true;
	} else {
		for (int i = 0; i < s1.n; i++)
			squeezed[s1.c[i]] = true;
	}

	char in[8192], out[8192];
	ssize_t n;
	int last = -1;
	while ((n = read(0, in, sizeof(in))) > 0) {
		size_t k = 0;
		for (ssize_t i = 0; i < n; i++) {
			int c = map[(unsigned char)in[i]];
			if (c < 0 || (c == last && squeezed[c]))
				continue;
			out[k++] = c;
			last = c;
		}
		if (fwrite(out, 1, k, stdout) != k)
			return 1;
	}
	return fflush(stdout) != 0;
usage:
	fprintf(stderr, "usage: tr [-cs] set1 set2\n       tr -d [-cs] set1 [set2]\n       tr -s set1\n");
	return 2;
}
