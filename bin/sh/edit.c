/*
 * The interactive shell's line editor, with history, completion and
 * suggestions.
 *
 * While a line is edited the terminal is in raw mode and the editor
 * draws the line itself: after each key it goes back to where the
 * prompt starts, clears to the end of the screen and draws the prompt
 * and the line again, in one write.  Lines longer than the screen is
 * wide wrap (and unwrap) correctly that way.
 *
 * Keys, as readline and most shells have them:
 *
 *   Left Right ^B ^F  Home End ^A ^E   move; ^Left ^Right, Alt-b Alt-f by words
 *   Backspace, Delete ^D   delete a character
 *   ^W, Alt-Backspace, Alt-d, ^U, ^K   delete a word back or on, to the
 *                     start or the end; ^Y puts back what was deleted last
 *   Up Down ^P ^N     older and newer lines from the history, among those
 *                     that start with what was typed before the first Up
 *   ^R                search the history for what is typed next; ^R again
 *                     for an older match; Enter runs it, ^G gives up
 *   Tab               complete the word at the cursor
 *   ^L                clear the screen
 *   ^C                abandon the line;  ^D on an empty line ends the input
 *
 * Completion: the first word of a command comes from the builtins and
 * the programs in $PATH, a word starting with $ from the environment,
 * and other words from file names (only directories after cd).  When
 * the matches go on alike, as far as they do is inserted; when they
 * do not, they are listed.
 *
 * Suggestions: at the end of the line the editor shows in grey how it
 * may go on: as the newest line in the history that starts with what
 * is typed, or else as the only completion of the last word.  Right,
 * End or ^F take all of it, ^Right or Alt-f its next word.
 *
 * The history is kept in $HOME/.sh_history, a line at a time, and
 * written as each line is run, so that shells share it.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <inix/tty.h>
#include "edit.h"

#define EDIT_MAX    4096        /* the longest line (as sh's MAX_LINE) */
#define HIST_MAX    500         /* lines remembered */
#define LIST_MAX    200         /* completions listed */

#define CTRL(c)     ((c) & 0x1f)
#define DEL         0x7f

/* Keys beyond the bytes. */
enum {
	K_UP = 0x100, K_DOWN, K_RIGHT, K_LEFT, K_HOME, K_END, K_DELETE,
	K_WORD_RIGHT, K_WORD_LEFT, K_NONE,
	K_ALT = 0x200,              /* | a byte: Alt (or Esc) and that key */
};

struct line {
	char buf[EDIT_MAX];
	size_t len, pos;            /* the cursor is before buf[pos] */
	const char *prompt;
	int plen;                   /* the prompt's width on the screen */
	int cols;                   /* the terminal's */
	int cursor_row;             /* where the cursor is, from the prompt's row */
	int end_row;                /* the last row drawn */
	bool end_blank;             /* the last row is empty (the end was at a row's end) */
	bool no_hint;
	char hint[EDIT_MAX];        /* the suggestion after the end */
};

static char *history[HIST_MAX];
static int nhistory;
static char hist_path[PATH_MAX];   /* "": not kept */
static char killed[EDIT_MAX];      /* for ^Y */

/* ---------------------------------------------------------------- output */

static char out[4 * EDIT_MAX];
static size_t nout;

static void flush_out(void)
{
	for (size_t done = 0; done < nout;) {
		ssize_t n = write(1, out + done, nout - done);
		if (n <= 0)
			break;
		done += n;
	}
	nout = 0;
}

static void emit(const char *s, size_t n)
{
	while (n > 0) {
		if (nout == sizeof(out))
			flush_out();
		size_t k = sizeof(out) - nout < n ? sizeof(out) - nout : n;
		memcpy(out + nout, s, k);
		nout += k;
		s += k;
		n -= k;
	}
}

static void emits(const char *s)
{
	emit(s, strlen(s));
}

static void emitf(const char *fmt, ...)
{
	char b[64];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	emits(b);
}

/* How wide s is on the screen: escape sequences take no room. */
static int width(const char *s)
{
	int w = 0;
	while (*s) {
		if (*s == '\033') {
			if (*++s == '[')
				while (*++s && !(*s >= 0x40 && *s <= 0x7e))
					;
			if (*s)
				s++;
			continue;
		}
		w += (unsigned char)*s++ >= 0x20;
	}
	return w;
}

static void suggest(struct line *l);

/* Draw the prompt and the line again, and put the cursor in its place. */
static void refresh(struct line *l)
{
	suggest(l);
	if (l->cursor_row > 0)
		emitf("\033[%dA", l->cursor_row);
	emits("\r\033[J");
	emits(l->prompt);
	emit(l->buf, l->len);
	size_t hlen = strlen(l->hint);
	if (hlen) {
		emits("\033[90m");
		emit(l->hint, hlen);
		emits("\033[0m");
	}
	/* A terminal wraps only when a character follows: wrap here, to know where we are. */
	int end = l->plen + l->len + hlen;
	l->end_blank = end > 0 && end % l->cols == 0;
	if (l->end_blank)
		emits("\n");
	int cur = l->plen + l->pos, row = cur / l->cols, col = cur % l->cols;
	l->end_row = end / l->cols;
	if (l->end_row > row)
		emitf("\033[%dA", l->end_row - row);
	emits("\r");
	if (col)
		emitf("\033[%dC", col);
	l->cursor_row = row;
	flush_out();
}

/* Go below what is drawn, to the start of a new line. */
static void leave(struct line *l)
{
	if (l->end_row > l->cursor_row)
		emitf("\033[%dB", l->end_row - l->cursor_row);
	emits(l->end_blank ? "\r" : "\r\n");
	l->cursor_row = l->end_row = 0;
	flush_out();
}

/* ------------------------------------------------------------------ keys */

static int getbyte(void)
{
	unsigned char c;
	ssize_t n = read(0, &c, 1);
	if (n == 1)
		return c;
	if (n < 0 && errno == EINTR)
		return CTRL('c');       /* a signal (SIGINT from kill): as ^C */
	return -1;
}

/* A key: a byte, or K_* for an escape sequence (VT100 and xterm's). */
static int getkey(void)
{
	char params[8];
	size_t n = 0;
	int c = getbyte(), f;

	if (c != '\033')
		return c;
	if ((c = getbyte()) < 0)
		return c;
	if (c != '[' && c != 'O')
		return K_ALT | c;
	while ((f = getbyte()) >= 0 && ((f >= '0' && f <= '9') || f == ';'))
		if (n < sizeof(params) - 1)
			params[n++] = f;
	if (f < 0)
		return f;
	params[n] = '\0';
	bool modified = strchr(params, ';') != NULL;   /* ^Left is ESC [1;5D */
	switch (f) {
	case 'A': return K_UP;
	case 'B': return K_DOWN;
	case 'C': return modified ? K_WORD_RIGHT : K_RIGHT;
	case 'D': return modified ? K_WORD_LEFT : K_LEFT;
	case 'H': return K_HOME;
	case 'F': return K_END;
	case '~':
		switch (atoi(params)) {
		case 1: case 7: return K_HOME;
		case 4: case 8: return K_END;
		case 3: return K_DELETE;
		}
	}
	return K_NONE;
}

/* --------------------------------------------------------------- editing */

static void insert(struct line *l, const char *s, size_t n)
{
	if (n > sizeof(l->buf) - 1 - l->len)
		n = sizeof(l->buf) - 1 - l->len;
	memmove(l->buf + l->pos + n, l->buf + l->pos, l->len - l->pos);
	memcpy(l->buf + l->pos, s, n);
	l->len += n;
	l->pos += n;
	l->buf[l->len] = '\0';
}

/* Delete buf[from, to), keeping it for ^Y if 'keep'. */
static void cut(struct line *l, size_t from, size_t to, bool keep)
{
	if (keep && to > from) {
		memcpy(killed, l->buf + from, to - from);
		killed[to - from] = '\0';
	}
	memmove(l->buf + from, l->buf + to, l->len - to);
	l->len -= to - from;
	l->buf[l->len] = '\0';
	if (l->pos >= to)
		l->pos -= to - from;
	else if (l->pos > from)
		l->pos = from;
}

static void set_line(struct line *l, const char *s)
{
	l->len = l->pos = 0;
	l->buf[0] = '\0';
	insert(l, s, strlen(s));
}

static bool word_char(char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
	       c == '_';
}

/* Words for Alt-b, Alt-f and Alt-d: letters, digits and _. */
static size_t word_back(const struct line *l, size_t p)
{
	while (p > 0 && !word_char(l->buf[p - 1]))
		p--;
	while (p > 0 && word_char(l->buf[p - 1]))
		p--;
	return p;
}

static size_t word_on(const char *s, size_t len, size_t p)
{
	while (p < len && !word_char(s[p]))
		p++;
	while (p < len && word_char(s[p]))
		p++;
	return p;
}

/* For ^W: back to the start of a word between blanks. */
static size_t blank_word_back(const struct line *l, size_t p)
{
	while (p > 0 && l->buf[p - 1] == ' ')
		p--;
	while (p > 0 && l->buf[p - 1] != ' ')
		p--;
	return p;
}

/* Take the suggestion, or its next word only. */
static void accept(struct line *l, bool one_word)
{
	size_t n = strlen(l->hint);
	if (one_word)
		n = word_on(l->hint, n, 0);
	insert(l, l->hint, n);
}

/* --------------------------------------------------------------- history */

static void hist_push(char *line)
{
	if (nhistory == HIST_MAX) {
		free(history[0]);
		memmove(history, history + 1, (HIST_MAX - 1) * sizeof(*history));
		nhistory--;
	}
	history[nhistory++] = line;
}

static void write_line(int fd, const char *s)
{
	size_t n = strlen(s);
	char buf[EDIT_MAX + 1];
	memcpy(buf, s, n);
	buf[n] = '\n';
	write(fd, buf, n + 1);
}

/* Write the file again with only what is remembered. */
static void hist_save(void)
{
	int fd = open(hist_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		return;
	for (int i = 0; i < nhistory; i++)
		write_line(fd, history[i]);
	close(fd);
}

void edit_init(void)
{
	const char *home = getenv("HOME");
	if (!home || snprintf(hist_path, sizeof(hist_path), "%s/.sh_history", home) >=
		     (int)sizeof(hist_path)) {
		hist_path[0] = '\0';
		return;
	}
	FILE *f = fopen(hist_path, "r");
	if (!f)
		return;
	char *line = NULL;
	size_t cap = 0;
	ssize_t n;
	int lines = 0;
	while ((n = getline(&line, &cap, f)) > 0) {
		if (line[n - 1] == '\n')
			line[--n] = '\0';
		char *copy = n > 0 && n < EDIT_MAX ? strdup(line) : NULL;
		if (copy) {
			hist_push(copy);
			lines++;
		}
	}
	free(line);
	fclose(f);
	if (lines > 2 * HIST_MAX)
		hist_save();            /* (so that it does not grow forever) */
}

void edit_remember(const char *line)
{
	size_t n = strlen(line);
	while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == ' ' || line[n - 1] == '\t'))
		n--;
	if (n == 0 || n >= EDIT_MAX || line[0] == ' ')
		return;
	if (nhistory && strncmp(history[nhistory - 1], line, n) == 0 &&
	    history[nhistory - 1][n] == '\0')
		return;                 /* the same again */
	char *copy = strndup(line, n);
	if (!copy)
		return;
	hist_push(copy);
	if (*hist_path) {
		int fd = open(hist_path, O_WRONLY | O_APPEND | O_CREAT, 0600);
		if (fd >= 0) {
			write_line(fd, copy);
			close(fd);
		}
	}
}

int edit_history(int argc, char **argv)
{
	if (argc == 2 && strcmp(argv[1], "-c") == 0) {
		for (int i = 0; i < nhistory; i++)
			free(history[i]);
		nhistory = 0;
		if (*hist_path)
			hist_save();
		return 0;
	}
	if (argc > 1) {
		fprintf(stderr, "usage: history [-c]\n");
		return 2;
	}
	for (int i = 0; i < nhistory; i++)
		printf("%5d  %s\n", i + 1, history[i]);
	return 0;
}

/* ------------------------------------------------------------ completion */

struct cands {
	char **v;
	size_t n, cap;
};

static void cand_add(struct cands *c, const char *s)
{
	if (c->n == c->cap) {
		size_t cap = c->cap ? 2 * c->cap : 32;
		char **v = realloc(c->v, cap * sizeof(*v));
		if (!v)
			return;
		c->v = v;
		c->cap = cap;
	}
	if ((c->v[c->n] = strdup(s)))
		c->n++;
}

static void cand_free(struct cands *c)
{
	for (size_t i = 0; i < c->n; i++)
		free(c->v[i]);
	free(c->v);
	*c = (struct cands){ 0 };
}

static int cmp_str(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

/* Sort, and drop the same name found twice. */
static void cand_sort(struct cands *c)
{
	if (c->n == 0)
		return;
	qsort(c->v, c->n, sizeof(*c->v), cmp_str);
	size_t k = 1;
	for (size_t i = 1; i < c->n; i++) {
		if (strcmp(c->v[i], c->v[k - 1]) == 0)
			free(c->v[i]);
		else
			c->v[k++] = c->v[i];
	}
	c->n = k;
}

/* The builtins and the programs in $PATH: read again for each line. */
static struct cands commands;
static bool commands_stale = true;

static void load_commands(void)
{
	if (!commands_stale)
		return;
	commands_stale = false;
	cand_free(&commands);
	for (int i = 0; sh_builtins[i]; i++)
		cand_add(&commands, sh_builtins[i]);
	const char *path = getenv("PATH");
	for (path = path ? path : "/bin:/sbin"; *path;) {
		char dir[PATH_MAX];
		size_t n = strcspn(path, ":");
		snprintf(dir, sizeof(dir), "%.*s", (int)n, n ? path : ".");
		path += n + (path[n] == ':');
		DIR *d = opendir(dir);
		if (!d)
			continue;
		struct dirent *e;
		while ((e = readdir(d)))
			if (e->d_type != DT_DIR && e->d_name[0] != '.')
				cand_add(&commands, e->d_name);
		closedir(d);
	}
	cand_sort(&commands);
}

/* The word being completed. */
struct word {
	size_t start;               /* where it starts in the line */
	char text[EDIT_MAX];        /* up to the cursor, without its quoting */
	char quote;                 /* a quote open at the cursor, or 0 */
	enum { W_COMMAND, W_FILE, W_DIR } kind;
};

/*
 * Find the word that ends at pos, and what it is: a command, the first
 * word after a start of line, |, ; or &; the file of a redirection; or
 * an argument (a directory for cd).
 */
static void find_word(const char *buf, size_t pos, struct word *w)
{
	bool cmd = true, redirect = false, in_word = false, word_cmd = true, word_redirect = false;
	char q = 0, cmd_name[8] = "";
	size_t n = 0;

	for (size_t i = 0; i < pos; i++) {
		char c = buf[i];
		if (!q && (c == ' ' || c == '\t' || strchr("|;&<>", c))) {
			if (in_word && word_cmd) {
				w->text[n] = '\0';
				strlcpy(cmd_name, w->text, sizeof(cmd_name));
				cmd = false;
			}
			in_word = false;
			if (c == '|' || c == ';' || c == '&') {
				cmd = true;
				redirect = false;
			} else if (c == '<' || c == '>') {
				redirect = true;
			}
			continue;
		}
		if (!in_word) {
			in_word = true;
			w->start = i;
			n = 0;
			word_cmd = cmd && !redirect;
			word_redirect = redirect;
			redirect = false;
		}
		if (q) {
			if (c == q)
				q = 0;
			else if (q == '"' && c == '\\' && i + 1 < pos)
				w->text[n++] = buf[++i];
			else
				w->text[n++] = c;
		} else if (c == '\'' || c == '"') {
			q = c;
		} else if (c == '\\' && i + 1 < pos) {
			w->text[n++] = buf[++i];
		} else {
			w->text[n++] = c;
		}
	}
	if (!in_word) {
		w->start = pos;
		n = 0;
		word_cmd = cmd && !redirect;
		word_redirect = redirect;
	}
	w->text[n] = '\0';
	w->quote = q;
	w->kind = word_cmd ? W_COMMAND :
		  !word_redirect && strcmp(cmd_name, "cd") == 0 ? W_DIR : W_FILE;
}

/* What the word may become: whole words, a directory's ending in '/'. */
static void completions(const struct word *w, struct cands *c)
{
	const char *t = w->text;
	size_t tl = strlen(t);

	if (t[0] == '$' && !strchr(t, '/')) {
		extern char **environ;
		for (char **e = environ; e && *e; e++) {
			char name[256];
			size_t k = strcspn(*e, "=");
			if (k < sizeof(name) - 1 && strncmp(*e, t + 1, tl - 1) == 0) {
				snprintf(name, sizeof(name), "$%.*s", (int)k, *e);
				cand_add(c, name);
			}
		}
		cand_sort(c);
		return;
	}
	if (w->kind == W_COMMAND && !strchr(t, '/')) {
		load_commands();
		for (size_t i = 0; i < commands.n; i++)
			if (strncmp(commands.v[i], t, tl) == 0)
				cand_add(c, commands.v[i]);
		return;
	}

	/* A file: the names in its directory that start as it ends. */
	const char *slash = strrchr(t, '/');
	const char *base = slash ? slash + 1 : t;
	size_t dlen = base - t, blen = strlen(base);
	char dir[PATH_MAX];
	snprintf(dir, sizeof(dir), "%.*s", (int)dlen, t);
	DIR *d = opendir(dlen ? dir : ".");
	if (!d)
		return;
	struct dirent *e;
	while ((e = readdir(d))) {
		if (strncmp(e->d_name, base, blen) != 0 || strcmp(e->d_name, ".") == 0 ||
		    strcmp(e->d_name, "..") == 0 || (e->d_name[0] == '.' && base[0] != '.'))
			continue;           /* dot files only for a word starting with a dot */
		char full[PATH_MAX];
		snprintf(full, sizeof(full), "%s%s", dir, e->d_name);
		bool is_dir = e->d_type == DT_DIR;
		struct stat st;
		if ((e->d_type == DT_LNK || e->d_type == DT_UNKNOWN) && stat(full, &st) == 0)
			is_dir = S_ISDIR(st.st_mode);
		if (w->kind == W_DIR && !is_dir)
			continue;
		if (is_dir)
			strlcat(full, "/", sizeof(full));
		cand_add(c, full);
	}
	closedir(d);
	cand_sort(c);
}

/* Quote s for where it goes: in a word, or in single or double quotes. */
static size_t escape(const char *s, char quote, char *out, size_t max)
{
	size_t n = 0;
	for (; *s && n + 2 < max; s++) {
		bool special = quote == '"' ? strchr("\"\\$", *s) != NULL :
			       !quote && strchr(" \t'\"\\$*?[]|&;<>()#", *s) != NULL;
		if (special)
			out[n++] = '\\';
		out[n++] = *s;
	}
	out[n] = '\0';
	return n;
}

static size_t common_length(const struct cands *c)
{
	size_t n = strlen(c->v[0]);
	for (size_t i = 1; i < c->n; i++) {
		size_t k = 0;
		while (k < n && c->v[i][k] == c->v[0][k])
			k++;
		n = k;
	}
	return n;
}

/* List the completions under the line, in columns of their last names. */
static void list(struct line *l, const struct cands *c)
{
	size_t n = c->n < LIST_MAX ? c->n : LIST_MAX, w = 0;
	const char **names = malloc(n * sizeof(*names));
	if (!names)
		return;
	for (size_t i = 0; i < n; i++) {
		const char *s = c->v[i];
		size_t len = strlen(s);
		const char *name = s + len - (len > 0);         /* (before a final '/') */
		while (name > s && name[-1] != '/')
			name--;
		names[i] = name;
		if (strlen(name) > w)
			w = strlen(name);
	}
	w += 2;
	size_t ncols = l->cols / w ? l->cols / w : 1, nrows = (n + ncols - 1) / ncols;
	l->no_hint = true;
	refresh(l);
	leave(l);
	for (size_t r = 0; r < nrows; r++) {
		for (size_t col = 0; col < ncols; col++) {
			size_t i = col * nrows + r;
			if (i >= n)
				break;
			emits(names[i]);
			if (col + 1 < ncols && i + nrows < n)
				emitf("%*s", (int)(w - strlen(names[i])), "");
		}
		emits("\r\n");
	}
	if (c->n > n)
		emitf("(and %zu more)\r\n", c->n - n);
	free(names);
	l->no_hint = false;
}

/* Tab: insert as much as the matches share, or list them. */
static void complete(struct line *l)
{
	struct word w;
	struct cands c = { 0 };
	char add[2 * EDIT_MAX];

	find_word(l->buf, l->pos, &w);
	completions(&w, &c);
	size_t tl = strlen(w.text);
	if (c.n == 0) {
		emits("\a");
	} else {
		size_t k = common_length(&c);
		if (k > tl || c.n == 1) {
			char rest[EDIT_MAX];
			snprintf(rest, sizeof(rest), "%.*s", (int)(k - tl), c.v[0] + tl);
			insert(l, add, escape(rest, w.quote, add, sizeof(add)));
			if (c.n == 1 && c.v[0][k - 1] != '/') {
				if (w.quote)
					insert(l, &w.quote, 1);
				insert(l, " ", 1);
			}
		} else {
			list(l, &c);
		}
	}
	cand_free(&c);
}

/* How the line may go on, for the grey suggestion. */
static void suggest(struct line *l)
{
	l->hint[0] = '\0';
	if (l->no_hint || l->pos != l->len || l->len == 0)
		return;
	for (int i = nhistory - 1; i >= 0; i--) {
		if (strncmp(history[i], l->buf, l->len) == 0 && history[i][l->len]) {
			strlcpy(l->hint, history[i] + l->len, sizeof(l->hint) - l->len);
			return;
		}
	}
	/* The only completion of the word being typed. */
	struct word w;
	struct cands c = { 0 };
	find_word(l->buf, l->len, &w);
	if (!*w.text)
		return;
	completions(&w, &c);
	size_t tl = strlen(w.text);
	if (c.n == 1 && strlen(c.v[0]) > tl)
		escape(c.v[0] + tl, w.quote, l->hint, sizeof(l->hint) - l->len);
	cand_free(&c);
}

/* ^R: search the history; returns the key that ended the search, for the editor. */
static int search(struct line *l)
{
	static char saved[EDIT_MAX];
	char query[64] = "", prompt[100];
	size_t qn = 0, saved_pos = l->pos;
	const char *saved_prompt = l->prompt;
	int saved_plen = l->plen, at = nhistory, key;
	bool found = true;

	strcpy(saved, l->buf);
	l->no_hint = true;
	for (;;) {
		snprintf(prompt, sizeof(prompt), "(%ssearch)'%s': ", found ? "" : "failed ", query);
		l->prompt = prompt;
		l->plen = width(prompt);
		refresh(l);
		key = getkey();
		int from;
		if (key == CTRL('r')) {
			from = at - 1;              /* an older one */
		} else if (key == DEL || key == '\b') {
			if (qn)
				query[--qn] = '\0';
			from = nhistory - 1;
		} else if (key >= 0x20 && key < DEL) {
			if (qn < sizeof(query) - 1) {
				query[qn++] = key;
				query[qn] = '\0';
			}
			from = at < nhistory ? at : nhistory - 1;   /* (it may match still) */
		} else {
			break;
		}
		found = false;
		for (int i = from; i >= 0; i--) {
			char *m = strstr(history[i], query);
			if (m) {
				at = i;
				set_line(l, history[i]);
				l->pos = m - history[i];
				found = true;
				break;
			}
		}
	}
	l->prompt = saved_prompt;
	l->plen = saved_plen;
	l->no_hint = false;
	if (key == CTRL('g')) {         /* give up: the line as it was */
		set_line(l, saved);
		l->pos = saved_pos;
		return K_NONE;
	}
	return key;
}

/* ---------------------------------------------------------------- lines */

/* Without a terminal to draw on. */
static char *plain_line(const char *prompt)
{
	static char buf[EDIT_MAX];

	fputs(prompt, stdout);
	fflush(stdout);
	if (!fgets(buf, sizeof(buf), stdin)) {
		if (ferror(stdin) && errno == EINTR) {
			clearerr(stdin);        /* ^C: a new prompt */
			return strcpy(buf, "");
		}
		return NULL;
	}
	buf[strcspn(buf, "\n")] = '\0';
	return buf;
}

/* Up and Down: the next line in the history (older if dir < 0) like the one typed. */
static void browse(struct line *l, int dir, int *hist, char *typed)
{
	if (*hist == nhistory)
		strlcpy(typed, l->buf, EDIT_MAX);
	size_t tl = strlen(typed);
	int i = *hist;
	for (i += dir; i >= 0 && i < nhistory; i += dir)
		if (strncmp(history[i], typed, tl) == 0 && strcmp(history[i], l->buf) != 0)
			break;
	if (i < 0) {
		emits("\a");                    /* no older one */
		return;
	}
	if (i > nhistory)
		return;
	*hist = i < nhistory ? i : nhistory;
	set_line(l, *hist < nhistory ? history[*hist] : typed);
}

char *edit_line(const char *prompt)
{
	static struct line l;
	static char typed[EDIT_MAX];
	int cols, rows, hist = nhistory;
	char *result = l.buf;

	fflush(stdout);
	fflush(stderr);
	if (!isatty(0) || tty_setraw(0, 1) < 0)
		return plain_line(prompt);
	memset(&l, 0, sizeof(l));
	l.prompt = prompt;
	l.plen = width(prompt);
	l.cols = tty_getsize(0, &cols, &rows) == 0 && cols > 0 ? cols : 80;
	commands_stale = true;
	refresh(&l);

	for (;;) {
		int key = getkey();
		bool browsing = false;
		if (key == CTRL('r'))
			key = search(&l);
		switch (key) {
		case -1:                        /* the terminal is gone */
			result = NULL;
			goto out;
		case '\r':
		case '\n':
			goto done;
		case CTRL('c'):
			l.pos = l.len;
			l.no_hint = true;
			refresh(&l);
			emits("^C");
			leave(&l);
			l.buf[0] = '\0';
			goto out;
		case CTRL('d'):
			if (l.len == 0) {
				result = NULL;
				goto out;
			}
			/* fall through */
		case K_DELETE:
			if (l.pos < l.len)
				cut(&l, l.pos, l.pos + 1, false);
			break;
		case DEL:
		case '\b':
			if (l.pos > 0)
				cut(&l, l.pos - 1, l.pos, false);
			break;
		case CTRL('a'):
		case K_HOME:
			l.pos = 0;
			break;
		case CTRL('e'):
		case K_END:
			if (l.pos == l.len)
				accept(&l, false);
			l.pos = l.len;
			break;
		case CTRL('b'):
		case K_LEFT:
			if (l.pos > 0)
				l.pos--;
			break;
		case CTRL('f'):
		case K_RIGHT:
			if (l.pos < l.len)
				l.pos++;
			else
				accept(&l, false);
			break;
		case K_WORD_LEFT:
		case K_ALT | 'b':
			l.pos = word_back(&l, l.pos);
			break;
		case K_WORD_RIGHT:
		case K_ALT | 'f':
			if (l.pos == l.len)
				accept(&l, true);
			else
				l.pos = word_on(l.buf, l.len, l.pos);
			break;
		case CTRL('w'):
			cut(&l, blank_word_back(&l, l.pos), l.pos, true);
			break;
		case K_ALT | DEL:
		case K_ALT | '\b':
			cut(&l, word_back(&l, l.pos), l.pos, true);
			break;
		case K_ALT | 'd':
			cut(&l, l.pos, word_on(l.buf, l.len, l.pos), true);
			break;
		case CTRL('u'):
			cut(&l, 0, l.pos, true);
			break;
		case CTRL('k'):
			cut(&l, l.pos, l.len, true);
			break;
		case CTRL('y'):
			insert(&l, killed, strlen(killed));
			break;
		case CTRL('l'):
			emits("\033[H\033[2J");
			l.cursor_row = 0;
			break;
		case '\t':
			complete(&l);
			break;
		case CTRL('p'):
		case K_UP:
			browse(&l, -1, &hist, typed);
			browsing = true;
			break;
		case CTRL('n'):
		case K_DOWN:
			browse(&l, 1, &hist, typed);
			browsing = true;
			break;
		default:
			if (key >= 0x20 && key < DEL) {
				char c = key;
				insert(&l, &c, 1);
			}
			break;
		}
		if (!browsing)
			hist = nhistory;        /* an edit: this is the line typed now */
		l.no_hint = hist != nhistory;
		refresh(&l);
	}
done:
	l.pos = l.len;
	l.no_hint = true;
	refresh(&l);
	leave(&l);
out:
	tty_setraw(0, 0);
	return result;
}
