/*
 * patch: apply a unified diff.
 *
 *   patch [-CNRs] [-d dir] [-i file] [-p n]
 *
 * Reads the diff (from file, or standard input) and changes each file it
 * names: the new name (after +++), or the old (after ---) if only that
 * one exists, less n leading components (-p; without it, the base name).
 * A hunk goes where it says, or the nearest place its old lines are, and
 * hunks that apply nowhere go to file.rej.  A file is written whole
 * beside the old one and renamed over it, keeping its mode; one made
 * from /dev/null is created (its directories too), and one changed to
 * /dev/null and left empty is removed.
 *
 *   -C   check only: change nothing
 *   -N   skip a hunk that is already applied (its new lines are there)
 *   -R   reverse the diff
 *   -s   say only what failed
 */
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Lines, each with its newline (but the last's, if the file has none). */
struct lines {
	char **v;
	size_t n, cap;
};

static void push(struct lines *l, char *s)
{
	if (l->n == l->cap) {
		l->cap = l->cap ? l->cap * 2 : 64;
		l->v = realloc(l->v, l->cap * sizeof(*l->v));
		if (!l->v)
			err(2, NULL);
	}
	l->v[l->n++] = s;
}

static void lines_free(struct lines *l)
{
	for (size_t i = 0; i < l->n; i++)
		free(l->v[i]);
	free(l->v);
	*l = (struct lines){ 0 };
}

/* A hunk: where its old lines start (1-based), and its old and new lines. */
struct hunk {
	long old_start;
	struct lines old, new;
	char *text;                     /* as it was in the diff, for file.rej */
	size_t textlen;
};

static bool check_only, forward_only, reverse, silent;
static int strip = -1;
static int failed;                      /* files with hunks that did not apply */

/* ---------------------------------------------------- reading the diff */

static FILE *in;
static char *line;
static size_t linecap;
static bool have_line;                  /* line holds one not yet used */

static bool next_line(void)
{
	if (have_line) {
		have_line = false;
		return true;
	}
	return getline(&line, &linecap, in) >= 0;
}

static void unread_line(void)
{
	have_line = true;
}

/* The file name of a ---/+++ line: up to a tab (a time may follow). */
static char *header_name(const char *s)
{
	s += 4;
	size_t n = strcspn(s, "\t\r\n");
	char *name = strndup(s, n);
	if (!name)
		err(2, NULL);
	return name;
}

/* name less strip components ("" if it has fewer); the base name for -1. */
static const char *strip_name(const char *name)
{
	if (strip < 0) {
		const char *b = strrchr(name, '/');
		return b ? b + 1 : name;
	}
	const char *p = name;
	for (int i = 0; i < strip; i++) {
		p = strchr(p, '/');
		if (!p)
			return "";
		while (*p == '/')
			p++;
	}
	return p;
}

static void append_text(struct hunk *h, const char *s)
{
	size_t n = strlen(s);
	h->text = realloc(h->text, h->textlen + n + 1);
	if (!h->text)
		err(2, NULL);
	memcpy(h->text + h->textlen, s, n + 1);
	h->textlen += n;
}

/* "\ No newline at end of file", after a line of the kind last: that line had none. */
static void no_newline(struct hunk *h, char last)
{
	struct lines *sides[2] = { last != '+' ? &h->old : NULL, last != '-' ? &h->new : NULL };
	for (int i = 0; i < 2; i++) {
		char *s = sides[i] && sides[i]->n ? sides[i]->v[sides[i]->n - 1] : NULL;
		size_t n = s ? strlen(s) : 0;
		if (n && s[n - 1] == '\n')
			s[n - 1] = '\0';
	}
}

/* "@@ -a[,b] +c[,d] @@": the hunk's lines, after it; false if malformed. */
static bool read_hunk(struct hunk *h)
{
	long a, b = 1, c, d = 1;
	const char *p = line + 4;
	char *e;
	a = strtol(p, &e, 10);
	if (*e == ',')
		b = strtol(e + 1, &e, 10);
	if (strncmp(e, " +", 2) != 0)
		return false;
	c = strtol(e + 2, &e, 10);
	if (*e == ',')
		d = strtol(e + 1, &e, 10);
	if (strncmp(e, " @@", 3) != 0)
		return false;
	(void)c;
	*h = (struct hunk){ .old_start = b ? a : a + 1 };
	append_text(h, line);

	char last = 0;                  /* the kind of the last line read */
	while ((b > 0 || d > 0) && next_line()) {
		char kind = line[0];
		if (kind == '\\') {
			append_text(h, line);
			no_newline(h, last);
			continue;
		}
		/* (An empty line is an empty context line whose space was lost.) */
		const char *text = kind == '\n' ? "\n" : line + 1;
		if (kind == '\n')
			kind = ' ';
		if (kind != ' ' && kind != '-' && kind != '+')
			return false;
		append_text(h, line);
		if (kind != '+') {
			push(&h->old, strdup(text));
			b--;
		}
		if (kind != '-') {
			push(&h->new, strdup(text));
			d--;
		}
		last = kind;
	}
	/* The marker may follow the last line. */
	if (next_line()) {
		if (line[0] == '\\') {
			append_text(h, line);
			no_newline(h, last);
		} else {
			unread_line();
		}
	}
	return b <= 0 && d <= 0;
}

/* ---------------------------------------------------- applying */

static bool read_file(const char *path, struct lines *l)
{
	FILE *f = fopen(path, "r");
	if (!f)
		return false;
	char *s = NULL;
	size_t cap = 0;
	ssize_t n;
	while ((n = getline(&s, &cap, f)) >= 0) {
		push(l, strndup(s, n));
		if (!l->v[l->n - 1])
			err(2, NULL);
	}
	free(s);
	fclose(f);
	return true;
}

/* Do lines from at on match want? */
static bool matches(const struct lines *file, size_t at, const struct lines *want)
{
	if (at + want->n > file->n)
		return false;
	for (size_t i = 0; i < want->n; i++)
		if (strcmp(file->v[at + i], want->v[i]) != 0)
			return false;
	return true;
}

/* Where want is, from the expected place outwards, not before from; -1 if nowhere. */
static long find(const struct lines *file, long expect, size_t from, const struct lines *want)
{
	long max = (long)file->n;
	if (expect < (long)from)
		expect = from;
	for (long off = 0; expect - off >= (long)from || expect + off <= max; off++) {
		if (expect + off <= max && matches(file, expect + off, want))
			return expect + off;
		if (off && expect - off >= (long)from && matches(file, expect - off, want))
			return expect - off;
	}
	return -1;
}

static void mkdirs(const char *path)
{
	char *p = strdup(path);
	if (!p)
		err(2, NULL);
	for (char *s = p + 1; (s = strchr(s, '/')); s++) {
		*s = '\0';
		mkdir(p, 0755);
		*s = '/';
	}
	free(p);
}

static void write_lines(const char *path, const struct lines *l, mode_t mode)
{
	char tmp[4096];
	snprintf(tmp, sizeof(tmp), "%s.patch%d", path, (int)getpid());
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, mode);
	FILE *f = fd >= 0 ? fdopen(fd, "w") : NULL;
	if (!f)
		err(2, "%s", tmp);
	for (size_t i = 0; i < l->n; i++)
		fputs(l->v[i], f);
	if (fflush(f) || fclose(f) || rename(tmp, path) < 0) {
		unlink(tmp);
		err(2, "%s", path);
	}
}

/* Apply the hunks to path (created if from /dev/null, removed if to it). */
static void apply(const char *path, struct hunk *hunks, size_t nhunks, bool create, bool remove)
{
	struct lines file = { 0 }, out = { 0 };
	struct stat st;
	mode_t mode = 0644;

	if (stat(path, &st) == 0) {
		mode = st.st_mode & 07777;
		if (!read_file(path, &file))
			err(2, "%s", path);
	} else if (remove && forward_only) {
		return;                 /* (removed already) */
	} else if (!create) {
		warnx("%s: %s", path, strerror(errno));
		failed++;
		return;
	}
	if (create && file.n) {
		/* (Made already: the diff was applied before.) */
		struct lines *new = reverse ? &hunks[0].old : &hunks[0].new;
		bool same = nhunks == 1 && file.n == new->n && matches(&file, 0, new);
		if (!(forward_only && same)) {
			warnx("%s: exists already%s", path, same ? " (applied before?)" : "");
			failed++;
		}
		lines_free(&file);
		return;
	}
	if (!silent)
		printf("patching file %s\n", path);

	size_t cursor = 0, nfailed = 0;
	long delta = 0;                 /* where hunks went, against where they said */
	FILE *rej = NULL;
	for (size_t i = 0; i < nhunks; i++) {
		struct hunk *h = &hunks[i];
		struct lines *old = reverse ? &h->new : &h->old, *new = reverse ? &h->old : &h->new;
		long expect = h->old_start - 1 + delta;
		long at = find(&file, expect, cursor, old);
		if (at < 0 && forward_only && find(&file, expect, cursor, new) >= 0) {
			if (!silent)
				printf("hunk %zu already applied\n", i + 1);
			continue;
		}
		if (at < 0) {
			nfailed++;
			if (!rej && !check_only) {
				char rpath[4096];
				snprintf(rpath, sizeof(rpath), "%s.rej", path);
				if (!(rej = fopen(rpath, "w")))
					err(2, "%s", rpath);
			}
			if (rej)
				fputs(h->text, rej);
			warnx("%s: hunk %zu failed (at line %ld)", path, i + 1, h->old_start);
			continue;
		}
		if (at != expect && !silent)
			printf("hunk %zu applied at line %ld (offset %ld)\n", i + 1, at + 1, at - expect);
		delta = at - (h->old_start - 1);
		for (; cursor < (size_t)at; cursor++)
			push(&out, strdup(file.v[cursor]));
		for (size_t k = 0; k < new->n; k++)
			push(&out, strdup(new->v[k]));
		cursor = at + old->n;
	}
	for (; cursor < file.n; cursor++)
		push(&out, strdup(file.v[cursor]));
	if (rej)
		fclose(rej);
	if (nfailed)
		failed++;

	if (!check_only) {
		if (remove && out.n == 0)
			unlink(path);
		else {
			if (create)
				mkdirs(path);
			write_lines(path, &out, mode);
		}
	}
	lines_free(&file);
	lines_free(&out);
}

/* ---------------------------------------------------- the diff's files */

static void patch_file(char *oldname, char *newname)
{
	bool create = strcmp(oldname, "/dev/null") == 0;
	bool remove = strcmp(newname, "/dev/null") == 0;
	if (reverse) {
		bool t = create;
		create = remove;
		remove = t;
	}
	/* The new name, unless the file is removed, or only the old one exists. */
	const char *o = strip_name(oldname), *n = strip_name(newname), *path;
	if (create)
		path = reverse ? o : n;
	else if (remove)
		path = reverse ? n : o;
	else
		path = access(n, F_OK) == 0 || access(o, F_OK) != 0 ? n : o;

	struct hunk *hunks = NULL;
	size_t nhunks = 0;
	while (next_line()) {
		if (strncmp(line, "@@ -", 4) != 0) {
			unread_line();
			break;
		}
		hunks = realloc(hunks, (nhunks + 1) * sizeof(*hunks));
		if (!hunks)
			err(2, NULL);
		if (!read_hunk(&hunks[nhunks]))
			errx(2, "%s: a malformed hunk", path ? path : "?");
		nhunks++;
	}
	if (!path || !*path)
		errx(2, "no file name for %s", newname);
	/*
	 * diff -N names a missing file as it would be, with the time 0: a
	 * single hunk from nothing makes the file, one to nothing removes it.
	 */
	if (nhunks == 1) {
		struct lines *old = reverse ? &hunks[0].new : &hunks[0].old;
		struct lines *new = reverse ? &hunks[0].old : &hunks[0].new;
		if (old->n == 0 && access(path, F_OK) != 0)
			create = true;
		if (new->n == 0)
			remove = true;
	}
	apply(path, hunks, nhunks, create, remove);
	for (size_t i = 0; i < nhunks; i++) {
		lines_free(&hunks[i].old);
		lines_free(&hunks[i].new);
		free(hunks[i].text);
	}
	free(hunks);
}

int main(int argc, char **argv)
{
	int c;
	const char *input = NULL, *dir = NULL;
	while ((c = getopt(argc, argv, "CNRsd:i:p:")) != -1) {
		switch (c) {
		case 'C': check_only = true; break;
		case 'N': forward_only = true; break;
		case 'R': reverse = true; break;
		case 's': silent = true; break;
		case 'd': dir = optarg; break;
		case 'i': input = optarg; break;
		case 'p': strip = atoi(optarg); break;
		default:
			fprintf(stderr, "usage: patch [-CNRs] [-d dir] [-i file] [-p n]\n");
			return 2;
		}
	}
	if (optind != argc)
		errx(2, "the diff comes from -i or standard input");
	if (dir && chdir(dir) < 0)              /* (first: -i is from there) */
		err(2, "%s", dir);
	in = input ? fopen(input, "r") : stdin;
	if (!in)
		err(2, "%s", input);

	bool any = false;
	while (next_line()) {
		if (strncmp(line, "--- ", 4) != 0)
			continue;               /* (headers, "diff -u ...", text) */
		char *oldname = header_name(line);
		if (!next_line() || strncmp(line, "+++ ", 4) != 0) {
			free(oldname);
			unread_line();
			continue;
		}
		char *newname = header_name(line);
		patch_file(oldname, newname);
		free(oldname);
		free(newname);
		any = true;
	}
	if (!any)
		errx(2, "no diff in the input");
	return failed ? 1 : 0;
}
