/*
 * sort: sort lines of text.
 *
 *   sort [-bcfnru] [-t sep] [-k field[,field]]... [-o out] [file ...]
 *
 * A key is the whole line, or with -k the fields from one to another
 * (a field is FIELD[.CHAR][flags], from 1; fields are separated by
 * blanks, which belong to the field after them, or with -t by sep).
 * Flags after a field (b f n r) apply to that key only.  Lines that
 * compare equal by every key are compared as whole lines, unless -u,
 * which keeps only the first of them.  The sort is stable.
 */
#include <ctype.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MAX_KEYS 16

struct key {
	int f1, c1;             /* where it starts: field, character (from 1) */
	int f2, c2;             /* where it ends (0: the line's end) */
	bool blank, fold, numeric, reverse;
};

static struct key keys[MAX_KEYS];
static int nkeys;
static struct key global;           /* the flags given alone */
static int sep = -1;                /* -t, or -1: blanks */
static bool unique;

static char **lines;
static size_t nlines, cap;

static void die(const char *fmt, const char *arg)
{
	fprintf(stderr, "sort: ");
	fprintf(stderr, fmt, arg);
	fputc('\n', stderr);
	exit(2);
}

static void read_lines(FILE *f)
{
	char *line = NULL;
	size_t lcap = 0;
	ssize_t n;
	while ((n = getline(&line, &lcap, f)) > 0) {
		if (line[n - 1] == '\n')
			line[n - 1] = '\0';
		if (nlines == cap) {
			cap = cap ? 2 * cap : 1024;
			lines = realloc(lines, cap * sizeof(*lines));
			if (!lines)
				die("%s", strerror(ENOMEM));
		}
		lines[nlines++] = strdup(line);
	}
	free(line);
}

/* Where field f (from 1) of s starts. */
static const char *field_start(const char *s, int f)
{
	for (int i = 1; i < f && *s; i++) {
		if (sep >= 0) {
			const char *p = strchr(s, sep);
			if (!p)
				return s + strlen(s);
			s = p + 1;
		} else {
			while (*s == ' ' || *s == '\t')
				s++;
			while (*s && *s != ' ' && *s != '\t')
				s++;
		}
	}
	return s;
}

/* The end of field f of s (its separator, or the line's end). */
static const char *field_end(const char *s, int f)
{
	s = field_start(s, f);
	if (sep >= 0) {
		const char *p = strchr(s, sep);
		return p ? p : s + strlen(s);
	}
	while (*s == ' ' || *s == '\t')
		s++;
	while (*s && *s != ' ' && *s != '\t')
		s++;
	return s;
}

/* The part of line s that key k covers: [*b, *e). */
static void key_span(const char *s, const struct key *k, const char **b, const char **e)
{
	const char *start = field_start(s, k->f1);
	if (k->blank)
		while (*start == ' ' || *start == '\t')
			start++;
	for (int i = 1; i < k->c1 && *start; i++)
		start++;
	const char *end;
	if (k->f2 == 0) {
		end = s + strlen(s);
	} else if (k->c2 == 0) {
		end = field_end(s, k->f2);
	} else {
		end = field_start(s, k->f2);
		if (k->blank)
			while (*end == ' ' || *end == '\t')
				end++;
		for (int i = 0; i < k->c2 && *end; i++)
			end++;
	}
	if (end < start)
		end = start;
	*b = start;
	*e = end;
}

/* Numbers, as -n compares them: [-]digits[.digits], leading blanks skipped. */
static int compare_numbers(const char *a, const char *ae, const char *b, const char *be)
{
	while (a < ae && isblank((unsigned char)*a))
		a++;
	while (b < be && isblank((unsigned char)*b))
		b++;
	char ba[64], bb[64];
	size_t la = ae - a < 63 ? (size_t)(ae - a) : 63, lb = be - b < 63 ? (size_t)(be - b) : 63;
	memcpy(ba, a, la);
	ba[la] = '\0';
	memcpy(bb, b, lb);
	bb[lb] = '\0';
	double x = strtod(ba, NULL), y = strtod(bb, NULL);
	return x < y ? -1 : x > y;
}

static int compare_text(const char *a, const char *ae, const char *b, const char *be, bool fold)
{
	while (a < ae && b < be) {
		int ca = (unsigned char)*a++, cb = (unsigned char)*b++;
		if (fold) {
			ca = toupper(ca);
			cb = toupper(cb);
		}
		if (ca != cb)
			return ca - cb;
	}
	return (a < ae) - (b < be);
}

static int compare_key(const char *x, const char *y, const struct key *k)
{
	const char *xb, *xe, *yb, *ye;
	key_span(x, k, &xb, &xe);
	key_span(y, k, &yb, &ye);
	int r = k->numeric ? compare_numbers(xb, xe, yb, ye) : compare_text(xb, xe, yb, ye, k->fold);
	return k->reverse ? -r : r;
}

/* By the keys only: equal lines here are the same to -u. */
static int compare_keys(const char *x, const char *y)
{
	if (nkeys == 0)
		return compare_key(x, y, &global);
	for (int i = 0; i < nkeys; i++) {
		int r = compare_key(x, y, &keys[i]);
		if (r)
			return r;
	}
	return 0;
}

static int compare(const char *x, const char *y)
{
	int r = compare_keys(x, y);
	if (r || unique)
		return r;
	/* The last resort: the whole line, as bytes. */
	r = strcmp(x, y);
	return global.reverse ? -r : r;
}

/* A stable merge sort (qsort is not). */
static void merge_sort(char **a, char **tmp, size_t n)
{
	if (n < 2)
		return;
	size_t h = n / 2;
	merge_sort(a, tmp, h);
	merge_sort(a + h, tmp, n - h);
	size_t i = 0, j = h, k = 0;
	while (i < h && j < n)
		tmp[k++] = compare(a[j], a[i]) < 0 ? a[j++] : a[i++];
	while (i < h)
		tmp[k++] = a[i++];
	while (j < n)
		tmp[k++] = a[j++];
	memcpy(a, tmp, n * sizeof(*a));
}

/* FIELD[.CHAR][flags] into *f, *c and the flags of k; the rest of s. */
static const char *parse_pos(const char *s, int *f, int *c, struct key *k)
{
	char *end;
	*f = strtol(s, &end, 10);
	if (end == s || *f < 1)
		die("bad key: %s", s);
	*c = 0;
	if (*end == '.') {
		s = end + 1;
		*c = strtol(s, &end, 10);
	}
	for (; *end && strchr("bfnr", *end); end++) {
		switch (*end) {
		case 'b': k->blank = true; break;
		case 'f': k->fold = true; break;
		case 'n': k->numeric = true; break;
		case 'r': k->reverse = true; break;
		}
	}
	return end;
}

static void add_key(const char *s)
{
	if (nkeys == MAX_KEYS)
		die("too many keys%s", "");
	struct key k = { 0 };
	const char *p = parse_pos(s, &k.f1, &k.c1, &k);
	if (k.c1 == 0)
		k.c1 = 1;
	if (*p == ',')
		p = parse_pos(p + 1, &k.f2, &k.c2, &k);
	if (*p)
		die("bad key: %s", s);
	keys[nkeys++] = k;
}

int main(int argc, char **argv)
{
	const char *out = NULL;
	bool check = false;
	int c;

	global.f1 = global.c1 = 1;
	while ((c = getopt(argc, argv, "bcfnrut:k:o:")) != -1) {
		switch (c) {
		case 'b': global.blank = true; break;
		case 'c': check = true; break;
		case 'f': global.fold = true; break;
		case 'n': global.numeric = true; break;
		case 'r': global.reverse = true; break;
		case 'u': unique = true; break;
		case 't':
			if (strlen(optarg) != 1)
				die("the separator is one character: %s", optarg);
			sep = (unsigned char)optarg[0];
			break;
		case 'k': add_key(optarg); break;
		case 'o': out = optarg; break;
		default:
			fprintf(stderr, "usage: sort [-bcfnru] [-t sep] [-k key]... [-o out] [file ...]\n");
			return 2;
		}
	}
	/* A key without flags of its own takes those given alone. */
	for (int i = 0; i < nkeys; i++) {
		struct key *k = &keys[i];
		if (!k->blank && !k->fold && !k->numeric && !k->reverse) {
			k->blank = global.blank;
			k->fold = global.fold;
			k->numeric = global.numeric;
			k->reverse = global.reverse;
		}
	}
	if (optind == argc)
		read_lines(stdin);
	for (int i = optind; i < argc; i++) {
		FILE *f = strcmp(argv[i], "-") == 0 ? stdin : fopen(argv[i], "r");
		if (!f)
			die("%s", argv[i]);
		read_lines(f);
		if (f != stdin)
			fclose(f);
	}
	if (check) {
		for (size_t i = 1; i < nlines; i++) {
			int r = compare(lines[i - 1], lines[i]);
			if (r > 0 || (unique && r == 0)) {
				fprintf(stderr, "sort: disorder: %s\n", lines[i]);
				return 1;
			}
		}
		return 0;
	}
	char **tmp = malloc((nlines ? nlines : 1) * sizeof(*tmp));
	merge_sort(lines, tmp, nlines);
	free(tmp);
	/* (Only now, so that sort -o f f reads f first.) */
	if (out && !freopen(out, "w", stdout))
		die("%s", out);
	for (size_t i = 0; i < nlines; i++) {
		if (unique && i > 0 && compare_keys(lines[i - 1], lines[i]) == 0)
			continue;
		puts(lines[i]);
	}
	return fflush(stdout) == 0 ? 0 : 2;
}
