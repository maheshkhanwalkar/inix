/*
 * diff: the differences between two files.
 *
 *   diff [-q] [-u | -U lines] [-b] file1 file2
 *
 * Without -u, POSIX's default format ("3c3", < old, --- , > new); with
 * -u, unified hunks with three (or -U) lines of context.  -q only says
 * whether they differ; -b treats runs of blanks as one, and ignores
 * them at the ends of lines.  Either file may be "-", standard input.
 * Exits 0 if they are the same, 1 if not, 2 on trouble.
 *
 * The lines that changed are found with Myers' O(ND) algorithm in its
 * linear-space form: the middle snake of the shortest edit script
 * splits the problem in two, until each part is all inserts or all
 * deletes.
 */
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

struct file {
	const char *name;
	char **line;
	unsigned *hash;
	int n;
	bool no_newline;        /* the last line has none */
	bool *changed;
	struct stat st;
};

static struct file fa, fb;
static bool blanks;             /* -b */
static int *vf, *vb;            /* the two V arrays, offset by voff */
static int voff;

static void die(const char *what)
{
	fprintf(stderr, "diff: %s: %s\n", what, strerror(errno));
	exit(2);
}

/* A line's hash, as -b sees it. */
static unsigned hash_line(const char *s)
{
	unsigned h = 5381;
	if (!blanks) {
		while (*s)
			h = h * 33 + (unsigned char)*s++;
		return h;
	}
	while (*s) {
		if (*s == ' ' || *s == '\t') {
			while (*s == ' ' || *s == '\t')
				s++;
			if (*s)
				h = h * 33 + ' ';
			continue;
		}
		h = h * 33 + (unsigned char)*s++;
	}
	return h;
}

static bool same_text(const char *a, const char *b)
{
	if (!blanks)
		return strcmp(a, b) == 0;
	for (;;) {
		bool sa = *a == ' ' || *a == '\t', sb = *b == ' ' || *b == '\t';
		while (*a == ' ' || *a == '\t')
			a++;
		while (*b == ' ' || *b == '\t')
			b++;
		if (!*a || !*b)
			return !*a && !*b;
		if (sa != sb || *a != *b)
			return false;
		a++;
		b++;
	}
}

static bool eq(int i, int j)
{
	return fa.hash[i] == fb.hash[j] && same_text(fa.line[i], fb.line[j]);
}

static void read_file(struct file *f)
{
	FILE *in = strcmp(f->name, "-") == 0 ? stdin : fopen(f->name, "r");
	if (!in || fstat(fileno(in), &f->st) < 0)
		die(f->name);
	if (S_ISDIR(f->st.st_mode)) {
		errno = EISDIR;
		die(f->name);
	}
	int cap = 0;
	char *buf = NULL;
	size_t bcap = 0;
	ssize_t len;
	while ((len = getline(&buf, &bcap, in)) > 0) {
		if (memchr(buf, '\0', len)) {
			/* (Binary: compared whole, by the caller, as different.) */
			f->n = -1;
			break;
		}
		f->no_newline = buf[len - 1] != '\n';
		if (!f->no_newline)
			buf[len - 1] = '\0';
		if (f->n == cap) {
			cap = cap ? 2 * cap : 256;
			f->line = realloc(f->line, cap * sizeof(*f->line));
			if (!f->line)
				die(f->name);
		}
		f->line[f->n++] = strdup(buf);
	}
	free(buf);
	if (in != stdin)
		fclose(in);
	if (f->n < 0)
		return;
	f->hash = malloc((f->n + 1) * sizeof(*f->hash));
	f->changed = calloc(f->n + 1, sizeof(*f->changed));
	for (int i = 0; i < f->n; i++)
		f->hash[i] = hash_line(f->line[i]);
}

/*
 * The middle snake of a[a0, a1) against b[b0, b1): a run of matching
 * lines from (*xs, *ys) to (*xe, *ye) on a shortest edit path, with
 * edits on both sides of it (the ends have been trimmed, so there are).
 */
static void middle_snake(int a0, int a1, int b0, int b1, int *xs, int *ys, int *xe, int *ye)
{
	int n = a1 - a0, m = b1 - b0, delta = n - m;
	bool odd = delta & 1;
	int *f = vf + voff, *b = vb + voff;

	f[1] = 0;
	b[delta - 1] = n;
	for (int d = 0; d <= (n + m + 1) / 2; d++) {
		for (int k = -d; k <= d; k += 2) {
			int x = k == -d || (k != d && f[k - 1] < f[k + 1]) ? f[k + 1] : f[k - 1] + 1;
			int y = x - k, sx = x, sy = y;
			while (x < n && y < m && eq(a0 + x, b0 + y))
				x++, y++;
			f[k] = x;
			if (odd && k >= delta - (d - 1) && k <= delta + (d - 1) && x >= b[k]) {
				*xs = a0 + sx, *ys = b0 + sy, *xe = a0 + x, *ye = b0 + y;
				return;
			}
		}
		for (int j = -d; j <= d; j += 2) {
			int k = delta + j;
			int x = j == d || (j != -d && b[k - 1] < b[k + 1]) ? b[k - 1] : b[k + 1] - 1;
			int y = x - k, ex = x, ey = y;
			while (x > 0 && y > 0 && eq(a0 + x - 1, b0 + y - 1))
				x--, y--;
			b[k] = x;
			if (!odd && k >= -d && k <= d && x <= f[k]) {
				*xs = a0 + x, *ys = b0 + y, *xe = a0 + ex, *ye = b0 + ey;
				return;
			}
		}
	}
	/* (Not reached: the paths always meet.) */
	*xs = *xe = a0;
	*ys = *ye = b0;
}

/* Mark the lines of a[a0, a1) and b[b0, b1) that a shortest edit changes. */
static void compare(int a0, int a1, int b0, int b1)
{
	while (a0 < a1 && b0 < b1 && eq(a0, b0))
		a0++, b0++;
	while (a0 < a1 && b0 < b1 && eq(a1 - 1, b1 - 1))
		a1--, b1--;
	if (a0 == a1) {
		while (b0 < b1)
			fb.changed[b0++] = true;
		return;
	}
	if (b0 == b1) {
		while (a0 < a1)
			fa.changed[a0++] = true;
		return;
	}
	int xs, ys, xe, ye;
	middle_snake(a0, a1, b0, b1, &xs, &ys, &xe, &ye);
	compare(a0, xs, b0, ys);
	compare(xe, a1, ye, b1);
}

/* ------------------------------------------------------------ output */

struct change {
	int a0, a1, b0, b1;     /* a[a0, a1) became b[b0, b1) */
};

static struct change *changes;
static int nchanges;

static void collect(void)
{
	int i = 0, j = 0, cap = 0;
	while (i < fa.n || j < fb.n) {
		if ((i < fa.n && fa.changed[i]) || (j < fb.n && fb.changed[j])) {
			struct change c = { i, i, j, j };
			while (c.a1 < fa.n && fa.changed[c.a1])
				c.a1++;
			while (c.b1 < fb.n && fb.changed[c.b1])
				c.b1++;
			if (nchanges == cap) {
				cap = cap ? 2 * cap : 64;
				changes = realloc(changes, cap * sizeof(*changes));
			}
			changes[nchanges++] = c;
			i = c.a1;
			j = c.b1;
		} else {
			i++;
			j++;
		}
	}
}

static void print_line(const char *mark, const struct file *f, int i)
{
	printf("%s%s\n", mark, f->line[i]);
	if (i == f->n - 1 && f->no_newline)
		puts("\\ No newline at end of file");
}

/* "a,b" (or just "a"), lines from 1. */
static void range(int from, int to)
{
	if (to - from > 1)
		printf("%d,%d", from + 1, to);
	else
		printf("%d", to > from ? to : from);
}

static void normal_format(void)
{
	for (int k = 0; k < nchanges; k++) {
		struct change *c = &changes[k];
		char op = c->a0 == c->a1 ? 'a' : c->b0 == c->b1 ? 'd' : 'c';
		range(c->a0, c->a1);
		putchar(op);
		range(c->b0, c->b1);
		putchar('\n');
		for (int i = c->a0; i < c->a1; i++)
			print_line("< ", &fa, i);
		if (op == 'c')
			puts("---");
		for (int j = c->b0; j < c->b1; j++)
			print_line("> ", &fb, j);
	}
}

static void header(const char *mark, const struct file *f)
{
	char when[64] = "";
	if (strcmp(f->name, "-") != 0) {
		struct tm tm;
		localtime_r(&f->st.st_mtime, &tm);
		strftime(when, sizeof(when), "\t%Y-%m-%d %H:%M:%S", &tm);
	}
	printf("%s %s%s\n", mark, f->name, when);
}

/* The start and length of a unified hunk's side ("0,0" when empty). */
static void unified_range(int from, int len)
{
	if (len == 1)
		printf("%d", from + 1);
	else
		printf("%d,%d", len ? from + 1 : from, len);
}

static void unified_format(int context)
{
	header("---", &fa);
	header("+++", &fb);
	for (int k = 0; k < nchanges;) {
		/* A hunk: changes no more than 2 * context lines apart. */
		int last = k;
		while (last + 1 < nchanges && changes[last + 1].a0 - changes[last].a1 <= 2 * context)
			last++;
		int a0 = changes[k].a0 - context, b0 = changes[k].b0 - context;
		if (a0 < 0) {
			b0 -= a0;
			a0 = 0;
		}
		if (b0 < 0) {
			a0 -= b0;
			b0 = 0;
		}
		int a1 = changes[last].a1 + context, b1 = changes[last].b1 + context;
		if (a1 > fa.n) {
			b1 -= a1 - fa.n;
			a1 = fa.n;
		}
		if (b1 > fb.n) {
			a1 -= b1 - fb.n;
			b1 = fb.n;
		}
		printf("@@ -");
		unified_range(a0, a1 - a0);
		printf(" +");
		unified_range(b0, b1 - b0);
		printf(" @@\n");
		int i = a0, j = b0;
		for (int c = k; c <= last; c++) {
			while (i < changes[c].a0)
				print_line(" ", &fa, i++), j++;
			while (i < changes[c].a1)
				print_line("-", &fa, i++);
			while (j < changes[c].b1)
				print_line("+", &fb, j++);
		}
		while (i < a1)
			print_line(" ", &fa, i++);
		k = last + 1;
	}
}

int main(int argc, char **argv)
{
	int c, context = -1;
	bool quiet = false;

	while ((c = getopt(argc, argv, "qubU:")) != -1) {
		switch (c) {
		case 'q': quiet = true; break;
		case 'u': context = 3; break;
		case 'U': context = atoi(optarg); break;
		case 'b': blanks = true; break;
		default:
			goto usage;
		}
	}
	if (argc - optind != 2)
		goto usage;
	fa.name = argv[optind];
	fb.name = argv[optind + 1];
	read_file(&fa);
	read_file(&fb);
	if (fa.n < 0 || fb.n < 0) {
		/* Binary files: the same only if every byte is. */
		bool same = false;
		if (fa.n < 0 && fb.n < 0 && strcmp(fa.name, "-") && strcmp(fb.name, "-")) {
			FILE *x = fopen(fa.name, "r"), *y = fopen(fb.name, "r");
			int cx, cy;
			if (x && y) {
				do {
					cx = getc(x);
					cy = getc(y);
				} while (cx == cy && cx != EOF);
				same = cx == cy;
			}
		}
		if (same)
			return 0;
		printf("Binary files %s and %s differ\n", fa.name, fb.name);
		return 1;
	}
	voff = fa.n + fb.n + 2;
	vf = malloc((2 * voff + 2) * sizeof(*vf));
	vb = malloc((2 * voff + 2) * sizeof(*vb));
	compare(0, fa.n, 0, fb.n);
	/* (A last line differing only in its newline is a change too.) */
	if (fa.n && fb.n && fa.no_newline != fb.no_newline && !fa.changed[fa.n - 1] &&
	    !fb.changed[fb.n - 1])
		fa.changed[fa.n - 1] = fb.changed[fb.n - 1] = true;
	collect();
	if (nchanges == 0)
		return 0;
	if (quiet)
		printf("Files %s and %s differ\n", fa.name, fb.name);
	else if (context >= 0)
		unified_format(context);
	else
		normal_format();
	return fflush(stdout) == 0 ? 1 : 2;
usage:
	fprintf(stderr, "usage: diff [-q] [-u | -U lines] [-b] file1 file2\n");
	return 2;
}
