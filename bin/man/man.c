/*
 * man: show manual pages.
 *
 *   man [section] name      the page about name (in that section)
 *   man -k [word]           the pages whose name or summary has word
 *
 * Pages are in /share/man, in the format of man(5).  man fills their
 * paragraphs to the screen's width, puts the options and the synopsis
 * together from what the page says about them, and shows the result
 * through more(1) when its output is a terminal.
 */
#include <ctype.h>
#include <err.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <inix/man.h>
#include <inix/spawn.h>
#include <inix/sys.h>

static int cols = 80;
static bool bold_ok;            /* the output is a terminal */

#define INDENT  4               /* of text under a heading */
#define WIDTH   80              /* at most, however wide the screen: easier to read */
#define TAG     8               /* of an option's description */

static void bold(const char *s)
{
	printf(bold_ok ? "\033[1m%s\033[0m" : "%s", s);
}

/* ---------------------------------------------------------- paragraphs */

static char para[4096];         /* the words of the paragraph being filled */
static size_t npara;
static int para_indent = INDENT;
static int para_first;          /* columns already used on its first line, or 0 */

static void para_add(const char *text)
{
	size_t n = strlen(text);
	if (npara + n + 2 >= sizeof(para))
		return;
	if (npara)
		para[npara++] = ' ';
	memcpy(para + npara, text, n + 1);
	npara += n;
}

/* Print the paragraph filled to the width, and start another. */
static void para_end(void)
{
	if (!npara) {
		if (para_first)
			putchar('\n');         /* an option's tag with nothing after it */
		para_first = 0;
		return;
	}
	int width = cols - 1 - para_indent, col;
	if (width < 20)
		width = 20;
	if (para_first) {
		col = para_first;       /* after an option's tag, on its line */
	} else {
		printf("%*s", para_indent, "");
		col = para_indent;
	}
	bool line_empty = true, sentence_end = false;
	for (char *w = strtok(para, " \t"); w; w = strtok(NULL, " \t")) {
		int n = (int)strlen(w), space = sentence_end ? 2 : 1;
		if (!line_empty && col + space + n > para_indent + width) {
			printf("\n%*s", para_indent, "");
			col = para_indent;
			line_empty = true;
		}
		if (!line_empty) {
			printf("%*s", space, "");
			col += space;
		}
		fputs(w, stdout);
		col += n;
		line_empty = false;
		/* Two spaces after a sentence, as the pages are written ("(." is not one). */
		sentence_end = n > 1 && strchr(".?!", w[n - 1]) && isalnum((unsigned char)w[n - 2]);
	}
	putchar('\n');
	npara = 0;
	para_first = 0;
}

/* ----------------------------------------------------------------- page */

static const char *section_title(int section)
{
	switch (section) {
	case 1: return "General Commands Manual";
	case 5: return "File Formats Manual";
	case 8: return "System Manager's Manual";
	default: return "Inix Manual";
	}
}

static void heading(const char *s)
{
	para_end();
	putchar('\n');
	bold(s);
	putchar('\n');
	para_indent = INDENT;
}

/* "ls [-la1] [file ...]": the command in bold, then the rest filled. */
static void usage_line(const char *s)
{
	size_t n = strcspn(s, " ");
	char cmd[64];
	snprintf(cmd, sizeof(cmd), "%.*s", (int)n, s);
	printf("%*s", INDENT, "");
	bold(cmd);
	printf("%s\n", s + n);
}

/* An option's tag; its description follows on the same line if there is room. */
static void option(const char *flags)
{
	char flag[64], arg[64] = "";
	int n = sscanf(flags, "%63s %63s", flag, arg);
	if (n < 1)
		return;
	para_end();
	printf("%*s", INDENT, "");
	bold(flag);
	int len = INDENT + (int)strlen(flag);
	if (*arg) {
		printf(" %s", arg);
		len += 1 + (int)strlen(arg);
	}
	para_indent = INDENT + TAG;
	if (len < para_indent - 1) {
		printf("%*s", para_indent - len, "");
		para_first = para_indent;
	} else {
		putchar('\n');
	}
}

static void show(const char *path, const struct man_page *pg)
{
	FILE *f = fopen(path, "r");
	if (!f)
		err(1, "%s", path);

	char title[64], line[1024], *rest;
	snprintf(title, sizeof(title), "%s(%d)", pg->name, pg->section);
	for (char *p = title; *p; p++)
		*p = (char)toupper((unsigned char)*p);
	int pad = cols - 1 - 2 * (int)strlen(title) - (int)strlen(section_title(pg->section));
	pad = pad > 2 ? pad / 2 : 1;
	printf("%s%*s%s%*s%s\n", title, pad, "", section_title(pg->section), pad, "", title);

	heading("NAME");
	printf("%*s%s - %s\n", INDENT, "", pg->name, pg->brief);

	bool synopsis = false, options = false, described = false;
	while (fgets(line, sizeof(line), f)) {
		enum man_line kind = man_line(line, &rest);
		if (kind == ML_TEXT || kind == ML_LITERAL) {
			if (!described && !options) {
				heading("DESCRIPTION");
				described = true;
			}
		}
		switch (kind) {
		case ML_USAGE:
			if (!synopsis)
				heading("SYNOPSIS");
			synopsis = true;
			usage_line(rest);
			break;
		case ML_TEXT:
			para_add(rest);
			break;
		case ML_BLANK:
			if (npara) {
				para_end();
				putchar('\n');
			}
			break;
		case ML_LITERAL:
			para_end();
			if (*rest == '\t')
				rest++;
			printf("%*s%s\n", para_indent + 4, "", rest);
			break;
		case ML_OPT:
			if (!options)
				heading("OPTIONS");
			options = described = true;
			option(rest);
			break;
		case ML_SECTION:
			heading(rest);
			options = described = true;
			break;
		case ML_SEE: {
			heading("SEE ALSO");
			printf("%*s", INDENT, "");
			bool first = true;
			for (char *w = strtok(rest, " \t"); w; w = strtok(NULL, " \t")) {
				printf("%s%s", first ? "" : ", ", w);
				first = false;
			}
			putchar('\n');
			break;
		}
		default:
			break;      /* .brief, .args: said already, or only for programs */
		}
	}
	para_end();
	fclose(f);
}

/*
 * Show what comes next through more, if the output is a terminal.  The
 * pipe's ends and our saved input are close-on-exec, so that more gets
 * only its descriptors 0-2: holding the write end itself, it would never
 * see the end of the page, and wait for it (the terminal raw) forever.
 */
static int pager(void)
{
	int p[2];
	if (!isatty(1) || pipe2(p, O_CLOEXEC) < 0)
		return -1;
	char *argv[] = { "more", NULL };
	int in = fcntl(0, F_DUPFD_CLOEXEC, 0);
	dup2(p[0], 0);
	close(p[0]);
	int h = spawnvp("more", argv, NULL);
	dup2(in, 0);
	close(in);
	if (h < 0) {
		close(p[1]);
		return -1;
	}
	dup2(p[1], 1);
	close(p[1]);
	return h;
}

/* ---------------------------------------------------------------- -k */

struct found {
	char line[128];
};
static struct found *found;
static size_t nfound, found_cap;

static bool has(const char *s, const char *word)
{
	size_t n = strlen(word);
	for (; *s; s++)
		if (strncasecmp(s, word, n) == 0)
			return true;
	return n == 0;
}

static bool search(const char *name, int section, void *arg)
{
	struct man_page pg;
	if (man_load(name, section, &pg) < 0 || !(has(name, arg) || has(pg.brief, arg)))
		return true;
	if (nfound == found_cap) {
		found_cap = found_cap ? 2 * found_cap : 64;
		if (!(found = realloc(found, found_cap * sizeof(*found))))
			err(1, "out of memory");
	}
	snprintf(found[nfound++].line, sizeof(found->line), "%s(%d) - %s", name, section,
		 pg.brief);
	return true;
}

static int cmp_found(const void *a, const void *b)
{
	return strcmp(((const struct found *)a)->line, ((const struct found *)b)->line);
}

static int apropos(const char *word)
{
	man_each(search, (void *)word);
	qsort(found, nfound, sizeof(*found), cmp_found);
	for (size_t i = 0; i < nfound; i++)
		puts(found[i].line);
	if (nfound == 0) {
		fprintf(stderr, "man: nothing about %s\n", word);
		return 1;
	}
	return 0;
}

int main(int argc, char **argv)
{
	if (argc >= 2 && strcmp(argv[1], "-k") == 0)
		return apropos(argc > 2 ? argv[2] : "");

	int section = 0;
	if (argc == 3 && isdigit((unsigned char)argv[1][0]) && !argv[1][1])
		section = argv[1][0] - '0';
	else if (argc != 2 || argv[1][0] == '-') {
		fprintf(stderr, "usage: man [section] name\n       man -k [word]\n");
		return 2;
	}
	const char *name = argv[argc - 1];
	char path[PATH_MAX];
	struct man_page pg;
	if (man_find(name, section, path, sizeof(path)) < 0 || man_load(name, section, &pg) < 0) {
		if (section)
			fprintf(stderr, "man: no page for %s in section %d\n", name, section);
		else
			fprintf(stderr, "man: no page for %s\n", name);
		return 1;
	}

	if (isatty(1)) {
		bold_ok = true;
		struct winsize ws;
		if (ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0)
			cols = ws.ws_col;
		if (cols > WIDTH)
			cols = WIDTH;
	}
	int h = pager();
	show(path, &pg);
	fflush(stdout);
	if (h >= 0) {
		close(1);
		sys_wait(h, 0);
	}
	return 0;
}
