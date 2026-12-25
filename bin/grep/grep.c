/*
 * grep: print lines matching a pattern.
 *
 *   grep [-EFHhilLnoqrsvwxc] [-e pattern]... [-f file] [pattern] [file ...]
 *
 * Patterns are POSIX basic regular expressions (-E: extended, -F: fixed
 * strings); several (-e, -f, or newlines in one) match if any does.
 * Exits 0 if a line was selected, 1 if none was, 2 on trouble (unless
 * -q found one).
 */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <regex.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/stat.h>

static bool opt_E, opt_F, opt_i, opt_v, opt_c, opt_n, opt_l, opt_L, opt_q, opt_s;
static bool opt_o, opt_w, opt_x, opt_r;
static int with_names = -1;             /* -H 1, -h 0, -1: if several files */

struct pattern {
	char *text;
	size_t len;
	regex_t re;
};

static struct pattern *pats;
static int npats, pats_cap;
static int status = 1;

static void add_pattern(const char *s, size_t len)
{
	if (npats == pats_cap) {
		pats_cap = pats_cap ? 2 * pats_cap : 8;
		pats = realloc(pats, pats_cap * sizeof(*pats));
	}
	pats[npats].text = strndup(s, len);
	pats[npats++].len = len;
}

/* Each line of s is a pattern of its own. */
static void add_patterns(const char *s)
{
	for (;;) {
		const char *nl = strchr(s, '\n');
		add_pattern(s, nl ? (size_t)(nl - s) : strlen(s));
		if (!nl)
			break;
		s = nl + 1;
	}
}

static void compile(void)
{
	for (int i = 0; i < npats; i++) {
		if (opt_F)
			continue;
		int err = regcomp(&pats[i].re, pats[i].text,
				  (opt_E ? REG_EXTENDED : 0) | (opt_i ? REG_ICASE : 0));
		if (err) {
			char msg[128];
			regerror(err, &pats[i].re, msg, sizeof(msg));
			fprintf(stderr, "grep: %s: %s\n", pats[i].text, msg);
			exit(2);
		}
	}
}

static bool word_char(int c)
{
	return isalnum(c) || c == '_';
}

/* The first match of pattern p in line at or after from: [*so, *eo). */
static bool find(struct pattern *p, const char *line, size_t len, size_t from, size_t *so, size_t *eo)
{
	if (opt_F) {
		for (size_t i = from; i + p->len <= len; i++) {
			if ((opt_i ? strncasecmp(line + i, p->text, p->len)
				   : memcmp(line + i, p->text, p->len)) == 0) {
				*so = i;
				*eo = i + p->len;
				return true;
			}
		}
		return false;
	}
	regmatch_t m;
	if (from > len || regexec(&p->re, line + from, 1, &m, from ? REG_NOTBOL : 0) != 0)
		return false;
	*so = from + m.rm_so;
	*eo = from + m.rm_eo;
	return true;
}

/*
 * The first acceptable match of any pattern at or after from (-x: the
 * whole line; -w: a whole word), the earliest and then longest.
 */
static bool match(const char *line, size_t len, size_t from, size_t *mso, size_t *meo)
{
	bool found = false;
	for (int i = 0; i < npats; i++) {
		size_t at = from, so, eo;
		while (find(&pats[i], line, len, at, &so, &eo)) {
			bool ok = true;
			if (opt_x)
				ok = so == 0 && eo == len;
			else if (opt_w)
				ok = (so == 0 || !word_char((unsigned char)line[so - 1])) &&
				     (eo == len || !word_char((unsigned char)line[eo])) && eo > so;
			if (ok) {
				if (!found || so < *mso || (so == *mso && eo > *meo)) {
					*mso = so;
					*meo = eo;
				}
				found = true;
				break;
			}
			if (opt_x || so >= len)
				break;
			at = so + 1;    /* (-w: a later match may be a word) */
		}
	}
	return found;
}

static void prefix(const char *name, long lineno, char sep)
{
	if (name)
		printf("%s%c", name, sep);
	if (opt_n)
		printf("%ld%c", lineno, sep);
}

static void grep(FILE *f, const char *name)
{
	char *line = NULL;
	size_t cap = 0;
	ssize_t n;
	long count = 0, lineno = 0;

	while ((n = getline(&line, &cap, f)) > 0) {
		lineno++;
		if (line[n - 1] == '\n')
			line[--n] = '\0';
		size_t so, eo;
		bool hit = match(line, n, 0, &so, &eo);
		if (hit == opt_v)
			continue;
		count++;
		status = 0;
		if (opt_q)
			exit(0);
		if (opt_l || opt_L)
			break;
		if (opt_c)
			continue;
		if (opt_o && !opt_v) {
			/* Each match on its own line. */
			size_t at = 0;
			while (at <= (size_t)n && match(line, n, at, &so, &eo)) {
				if (eo > so) {
					prefix(name, lineno, ':');
					printf("%.*s\n", (int)(eo - so), line + so);
				}
				at = eo > so ? eo : so + 1;
			}
			continue;
		}
		prefix(name, lineno, ':');
		fwrite(line, 1, n, stdout);
		putchar('\n');
	}
	free(line);
	if (opt_l && count)
		printf("%s\n", name ? name : "(standard input)");
	else if (opt_L && !count)
		printf("%s\n", name ? name : "(standard input)");
	else if (opt_c && !opt_l && !opt_L) {
		if (name)
			printf("%s:", name);
		printf("%ld\n", count);
	}
}

static void grep_path(const char *path, bool top)
{
	struct stat st;
	if ((top ? stat(path, &st) : lstat(path, &st)) < 0) {
		if (!opt_s)
			fprintf(stderr, "grep: %s: %s\n", path, strerror(errno));
		status = 2;
		return;
	}
	if (S_ISDIR(st.st_mode)) {
		if (!opt_r) {
			if (!opt_s)
				fprintf(stderr, "grep: %s: is a directory\n", path);
			return;
		}
		DIR *d = opendir(path);
		if (!d) {
			if (!opt_s)
				fprintf(stderr, "grep: %s: %s\n", path, strerror(errno));
			status = 2;
			return;
		}
		struct dirent *e;
		while ((e = readdir(d))) {
			if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
				continue;
			char sub[PATH_MAX];
			snprintf(sub, sizeof(sub), "%s%s%s", path,
				 path[strlen(path) - 1] == '/' ? "" : "/", e->d_name);
			grep_path(sub, false);
		}
		closedir(d);
		return;
	}
	if (!top && !S_ISREG(st.st_mode))
		return;                         /* (-r: not devices, links or pipes) */
	FILE *f = fopen(path, "r");
	if (!f) {
		if (!opt_s)
			fprintf(stderr, "grep: %s: %s\n", path, strerror(errno));
		status = 2;
		return;
	}
	grep(f, with_names ? path : NULL);
	fclose(f);
}

static void usage(void)
{
	fprintf(stderr, "usage: grep [-EFHhilLnoqrsvwxc] [-e pattern]... [-f file] [pattern] [file ...]\n");
	exit(2);
}

int main(int argc, char **argv)
{
	int c;

	while ((c = getopt(argc, argv, "EFGHhilLnoqrRsvwxce:f:")) != -1) {
		switch (c) {
		case 'E': opt_E = true; break;
		case 'F': opt_F = true; break;
		case 'G': opt_E = opt_F = false; break;
		case 'H': with_names = 1; break;
		case 'h': with_names = 0; break;
		case 'i': opt_i = true; break;
		case 'l': opt_l = true; break;
		case 'L': opt_L = true; break;
		case 'n': opt_n = true; break;
		case 'o': opt_o = true; break;
		case 'q': opt_q = true; break;
		case 'r': case 'R': opt_r = true; break;
		case 's': opt_s = true; break;
		case 'v': opt_v = true; break;
		case 'w': opt_w = true; break;
		case 'x': opt_x = true; break;
		case 'c': opt_c = true; break;
		case 'e':
			add_patterns(optarg);
			break;
		case 'f': {
			FILE *f = strcmp(optarg, "-") ? fopen(optarg, "r") : stdin;
			if (!f) {
				fprintf(stderr, "grep: %s: %s\n", optarg, strerror(errno));
				return 2;
			}
			char *line = NULL;
			size_t cap = 0;
			ssize_t n;
			while ((n = getline(&line, &cap, f)) > 0)
				add_pattern(line, line[n - 1] == '\n' ? (size_t)n - 1 : (size_t)n);
			free(line);
			if (f != stdin)
				fclose(f);
			break;
		}
		default:
			usage();
		}
	}
	if (npats == 0) {
		if (optind == argc)
			usage();
		add_patterns(argv[optind++]);
	}
	compile();
	int nfiles = argc - optind;
	if (with_names < 0)
		with_names = nfiles > 1 || opt_r;
	if (nfiles == 0) {
		if (opt_r)
			grep_path(".", true);
		else
			grep(stdin, with_names ? "(standard input)" : NULL);
	}
	for (int i = optind; i < argc; i++) {
		if (!strcmp(argv[i], "-"))
			grep(stdin, with_names ? "(standard input)" : NULL);
		else
			grep_path(argv[i], true);
	}
	fflush(stdout);
	return status;
}
