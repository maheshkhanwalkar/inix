/*
 * Manual pages: finding them, and reading what a page says about its
 * command (see <inix/man.h> and man(5)).
 */
#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <inix/man.h>

static const struct {
	const char *name;
	enum man_line kind;
} directives[] = {
	{ "brief", ML_BRIEF }, { "usage", ML_USAGE }, { "args", ML_ARGS }, { "opt", ML_OPT },
	{ "sh", ML_SECTION },  { "see", ML_SEE },     { "so", ML_SO },
};

enum man_line man_line(char *line, char **rest)
{
	line[strcspn(line, "\n")] = '\0';
	*rest = line;
	if (line[0] == '\0')
		return ML_BLANK;
	if (line[0] == ' ' || line[0] == '\t')
		return ML_LITERAL;
	if (line[0] != '.' || line[1] < 'a' || line[1] > 'z')
		return ML_TEXT;         /* (".." or ". x" are text) */
	size_t n = strcspn(line + 1, " \t");
	char *r = line + 1 + n;
	r += strspn(r, " \t");
	*rest = r;
	for (size_t i = 0; i < sizeof(directives) / sizeof(directives[0]); i++)
		if (strlen(directives[i].name) == n && strncmp(line + 1, directives[i].name, n) == 0)
			return directives[i].kind;
	return ML_UNKNOWN;
}

/* The file of name(section), if there is one; follows .so (once). */
static bool page_file(const char *name, int section, char *path, size_t len)
{
	snprintf(path, len, "%s/man%d/%s.%d", MAN_DIR, section, name, section);
	FILE *f = fopen(path, "r");
	if (!f)
		return false;
	char line[256], *rest;
	if (fgets(line, sizeof(line), f) && man_line(line, &rest) == ML_SO)
		snprintf(path, len, "%s/%s", MAN_DIR, rest);
	fclose(f);
	return access(path, R_OK) == 0;
}

int man_find(const char *name, int section, char *path, size_t len)
{
	static const int order[] = { 1, 8, 5, 2, 3, 4, 6, 7, 9 };
	if (!*name || strchr(name, '/'))
		return -1;
	if (section)
		return page_file(name, section, path, len) ? 0 : -1;
	for (size_t i = 0; i < sizeof(order) / sizeof(order[0]); i++)
		if (page_file(name, order[i], path, len))
			return 0;
	return -1;
}

/* The words of s, split at blanks, into v: up to max of them, each 'size' bytes. */
static int words(char *s, char *v, size_t size, int max)
{
	int n = 0;
	for (char *w = strtok(s, " \t"); w && n < max; w = strtok(NULL, " \t"))
		strlcpy(v + size * n++, w, size);
	return n;
}

/*
 * Add a line of text to an option's description, up to the end of its
 * first sentence; one too long ends at a word, with "...".
 */
static void describe(struct man_opt *o, const char *text, bool *done)
{
	size_t n = strlen(o->desc), max = sizeof(o->desc) - 4;
	if (n && n < max)
		o->desc[n++] = ' ';
	for (; *text; text++) {
		if (*text == '.' && (text[1] == ' ' || text[1] == '\0')) {
			*done = true;
			break;
		}
		if (n == max) {
			while (n > 0 && o->desc[n - 1] != ' ')
				n--;            /* back to the last whole word */
			while (n > 0 && strchr(" ,;:", o->desc[n - 1]))
				n--;
			strcpy(o->desc + n, "...");
			*done = true;
			return;
		}
		o->desc[n++] = *text;
	}
	o->desc[n] = '\0';
}

int man_load(const char *name, int section, struct man_page *pg)
{
	char path[PATH_MAX];
	if (man_find(name, section, path, sizeof(path)) < 0)
		return -1;
	FILE *f = fopen(path, "r");
	if (!f)
		return -1;

	*pg = (struct man_page){ 0 };
	const char *base = strrchr(path, '/') + 1, *dot = strrchr(base, '.');
	snprintf(pg->name, sizeof(pg->name), "%.*s", (int)(dot - base), base);
	pg->section = atoi(dot + 1);

	struct man_opt *opt = NULL;     /* the option being described */
	bool described = false;
	char line[512], *rest;
	while (fgets(line, sizeof(line), f)) {
		switch (man_line(line, &rest)) {
		case ML_BRIEF:
			strlcpy(pg->brief, rest, sizeof(pg->brief));
			break;
		case ML_ARGS:
			pg->nargs = words(rest, pg->args[0], sizeof(pg->args[0]), MAN_ARGS);
			if (pg->nargs) {
				char *last = pg->args[pg->nargs - 1];
				size_t n = strlen(last);
				if ((pg->args_repeat = n > 3 && strcmp(last + n - 3, "...") == 0))
					last[n - 3] = '\0';
			}
			break;
		case ML_OPT: {
			opt = NULL;
			if (pg->nopts == MAN_OPTS)
				break;
			char w[2][32] = { "", "" };
			if (words(rest, w[0], sizeof(w[0]), 2) == 0)
				break;
			opt = &pg->opts[pg->nopts++];
			strlcpy(opt->flag, w[0], sizeof(opt->flag));
			strlcpy(opt->arg, w[1], sizeof(opt->arg));
			described = false;
			break;
		}
		case ML_TEXT:
			if (opt && !described)
				describe(opt, rest, &described);
			break;
		case ML_BLANK:
		case ML_LITERAL:
			described = true;   /* the first paragraph only */
			break;
		default:
			opt = NULL;
			break;
		}
	}
	fclose(f);
	return 0;
}

void man_each(bool (*fn)(const char *name, int section, void *arg), void *arg)
{
	DIR *top = opendir(MAN_DIR);
	if (!top)
		return;
	struct dirent *e;
	bool go = true;
	while (go && (e = readdir(top))) {
		if (strncmp(e->d_name, "man", 3) != 0 || !e->d_name[3])
			continue;
		int section = atoi(e->d_name + 3);
		char dir[PATH_MAX];
		snprintf(dir, sizeof(dir), "%s/%s", MAN_DIR, e->d_name);
		DIR *d = opendir(dir);
		if (!d)
			continue;
		struct dirent *p;
		while (go && (p = readdir(d))) {
			char *dot = strrchr(p->d_name, '.');
			if (p->d_name[0] == '.' || !dot || atoi(dot + 1) != section)
				continue;
			*dot = '\0';
			go = fn(p->d_name, section, arg);
		}
		closedir(d);
	}
	closedir(top);
}
