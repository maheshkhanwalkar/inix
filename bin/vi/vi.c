/*
 * vi: a screen editor, a subset of vi.
 *
 *   vi [+line | +/pattern] [file]
 *
 * Normal mode: motions (h j k l, arrows, w b e W B E, 0 ^ $, f t F T ; ,
 * gg G H M L, ^F ^B ^D ^U), with a count in front; the operators d c y
 * < > with a motion, or doubled for lines (dd); x X D C s S r ~ J p P;
 * i a I A o O to insert; u and ^R undo and redo, each change; . repeats
 * the last change; / ? n N search (POSIX regular expressions); ZZ
 * writes and quits; : an ex command.  Ex commands take a range (N,M .
 * $ %): :w [file], :w!, :q, :q!, :wq, :x, :e[!] file, :r file, :N,
 * :[range]d, :[range]s/re/replacement/[g], :set nu/nonu, :!command.
 *
 * Input that is not a terminal is taken as keys (an editor run from a
 * script: printf 'ihello\033:wq\n' | vi file), with nothing drawn.
 *
 * The file is an array of lines.  Each change saves the lines it will
 * touch before it starts, and the undo list keeps them: undoing puts
 * them back (and keeps what was there, for redo).
 */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <regex.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>

#undef CTRL                    /* (<termios.h> may have one) */
#define CTRL(c)   ((c) & 0x1f)
#define ESC       0x1b
#define TABSTOP   8

enum {
	K_UP = 1000, K_DOWN, K_LEFT, K_RIGHT, K_HOME, K_END, K_PGUP, K_PGDN, K_DEL,
	K_EOF,
};

struct line {
	char *s;
	size_t len, cap;
};

/* The file. */
static struct line *lines;
static size_t nlines, lines_cap;
static char *filename;
static bool modified;

/* The view. */
static size_t cy, cx;                   /* the cursor: line, byte in it */
static size_t top;                      /* the first line shown */
static int want = -1;                   /* the column vertical moves aim for */
static int rows = 24, cols = 80;        /* the terminal */
static bool numbers;                    /* :set nu */
static char message[256];
static bool tty_in, tty_out;
static struct termios cooked;

/* Insert mode. */
static bool inserting;
static size_t insert_top;               /* the first line of the change */

/* The unnamed register: what d, c, y and x took, for p and P. */
static struct {
	struct line *l;
	size_t n;
	bool linewise;
} reg;

/* Searching. */
static char *last_search;
static bool search_back;

/* f t F T, for ; and , */
static int last_find, last_find_char;

/* . : the keys of the last change, and those being recorded. */
static int *dot, *rec, queue[4096];
static size_t ndot, nrec, rec_cap, qhead, qtail;
static bool recording;

static void quit(int status);

/* ------------------------------------------------------------ lines */

static void *xrealloc(void *p, size_t n)
{
	p = realloc(p, n ? n : 1);
	if (!p) {
		quit(1);
	}
	return p;
}

static void line_reserve(struct line *l, size_t n)
{
	if (n + 1 > l->cap) {
		l->cap = n + 1 < 16 ? 16 : 2 * (n + 1);
		l->s = xrealloc(l->s, l->cap);
	}
}

static struct line make_line(const char *s, size_t len)
{
	struct line l = { 0 };
	line_reserve(&l, len);
	memcpy(l.s, s, len);
	l.len = len;
	l.s[len] = '\0';
	return l;
}

/* Insert n lines at 'at' (moved in: the array takes them). */
static void lines_insert(size_t at, struct line *l, size_t n)
{
	if (nlines + n > lines_cap) {
		lines_cap = 2 * (nlines + n) + 16;
		lines = xrealloc(lines, lines_cap * sizeof(*lines));
	}
	memmove(lines + at + n, lines + at, (nlines - at) * sizeof(*lines));
	memcpy(lines + at, l, n * sizeof(*lines));
	nlines += n;
}

static void lines_delete(size_t at, size_t n)
{
	for (size_t i = at; i < at + n; i++)
		free(lines[i].s);
	memmove(lines + at, lines + at + n, (nlines - at - n) * sizeof(*lines));
	nlines -= n;
}

/* A file always has a line, if only an empty one. */
static void keep_one(void)
{
	if (nlines == 0) {
		struct line l = make_line("", 0);
		lines_insert(0, &l, 1);
	}
}

static void insert_bytes(size_t y, size_t x, const char *s, size_t n)
{
	struct line *l = &lines[y];
	line_reserve(l, l->len + n);
	memmove(l->s + x + n, l->s + x, l->len - x + 1);
	memcpy(l->s + x, s, n);
	l->len += n;
}

static void delete_bytes(size_t y, size_t x, size_t n)
{
	struct line *l = &lines[y];
	if (x + n > l->len)
		n = l->len - x;
	memmove(l->s + x, l->s + x + n, l->len - x - n + 1);
	l->len -= n;
}

/* ------------------------------------------------------------- undo */

struct change {
	size_t top, nold, nnew;
	struct line *old;               /* the nold lines from top, as they were */
	size_t cy, cx;
	struct change *next;
};

static struct change *undos, *redos;
static struct {
	bool open;
	size_t top, n, total;
	struct line *old;
	size_t cy, cx;
} pending;

static struct line *copy_lines(size_t at, size_t n)
{
	struct line *c = xrealloc(NULL, n * sizeof(*c));
	for (size_t i = 0; i < n; i++)
		c[i] = make_line(lines[at + i].s, lines[at + i].len);
	return c;
}

static void free_change(struct change *c)
{
	for (size_t i = 0; i < c->nold; i++)
		free(c->old[i].s);
	free(c->old);
	free(c);
}

/*
 * A change will touch lines [top, top + n) (and may add or remove lines
 * there).  Inside an open change (an insert), it is part of that one.
 */
static void change_begin(size_t at, size_t n)
{
	if (pending.open)
		return;
	if (at + n > nlines)
		n = nlines - at;
	pending.open = true;
	pending.top = at;
	pending.n = n;
	pending.total = nlines;
	pending.old = copy_lines(at, n);
	pending.cy = cy;
	pending.cx = cx;
}

static void change_end(void)
{
	if (!pending.open)
		return;
	pending.open = false;
	if (nlines == pending.total) {
		size_t i = 0;
		while (i < pending.n && lines[pending.top + i].len == pending.old[i].len &&
		       memcmp(lines[pending.top + i].s, pending.old[i].s, pending.old[i].len) == 0)
			i++;
		if (i == pending.n) {           /* (as it was: nothing to undo) */
			for (i = 0; i < pending.n; i++)
				free(pending.old[i].s);
			free(pending.old);
			return;
		}
	}
	struct change *c = xrealloc(NULL, sizeof(*c));
	c->top = pending.top;
	c->nold = pending.n;
	c->nnew = pending.n + nlines - pending.total;
	c->old = pending.old;
	c->cy = pending.cy;
	c->cx = pending.cx;
	c->next = undos;
	undos = c;
	while (redos) {
		struct change *r = redos;
		redos = r->next;
		free_change(r);
	}
	modified = true;
}

/* Undo (or redo) the latest change of *from, keeping its inverse in *to. */
static void undo(struct change **from, struct change **to)
{
	struct change *c = *from;
	if (!c) {
		snprintf(message, sizeof(message), "Nothing to %s", from == &undos ? "undo" : "redo");
		return;
	}
	*from = c->next;
	struct change *inv = xrealloc(NULL, sizeof(*inv));
	inv->top = c->top;
	inv->nold = c->nnew;
	inv->nnew = c->nold;
	inv->old = copy_lines(c->top, c->nnew);
	inv->cy = cy;
	inv->cx = cx;
	lines_delete(c->top, c->nnew);
	lines_insert(c->top, c->old, c->nold);
	free(c->old);
	keep_one();
	cy = c->cy < nlines ? c->cy : nlines - 1;
	cx = c->cx;
	free(c);
	inv->next = *to;
	*to = inv;
	modified = true;
}

/* ------------------------------------------------------------ files */

static bool load(const char *path)
{
	FILE *f = fopen(path, "r");
	char *buf = NULL;
	size_t cap = 0;
	ssize_t n;

	lines_delete(0, nlines);
	if (!f) {
		keep_one();
		if (errno == ENOENT) {
			snprintf(message, sizeof(message), "\"%s\" [New file]", path);
			return true;
		}
		snprintf(message, sizeof(message), "%s: %s", path, strerror(errno));
		return false;
	}
	size_t bytes = 0;
	while ((n = getline(&buf, &cap, f)) > 0) {
		bytes += n;
		if (buf[n - 1] == '\n')
			n--;
		struct line l = make_line(buf, n);
		lines_insert(nlines, &l, 1);
	}
	free(buf);
	fclose(f);
	keep_one();
	snprintf(message, sizeof(message), "\"%s\" %zu lines, %zu bytes", path, nlines, bytes);
	return true;
}

/* Write lines [from, to] to path. */
static bool save(const char *path, size_t from, size_t to)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (fd < 0) {
		snprintf(message, sizeof(message), "%s: %s", path, strerror(errno));
		return false;
	}
	FILE *f = fdopen(fd, "w");
	size_t bytes = 0;
	for (size_t i = from; i <= to && i < nlines; i++) {
		fwrite(lines[i].s, 1, lines[i].len, f);
		fputc('\n', f);
		bytes += lines[i].len + 1;
	}
	if (fclose(f) != 0) {
		snprintf(message, sizeof(message), "%s: %s", path, strerror(errno));
		return false;
	}
	snprintf(message, sizeof(message), "\"%s\" %zu lines, %zu bytes written", path,
		 to - from + 1, bytes);
	return true;
}

/* ------------------------------------------------------------ terminal */

static void raw_mode(void)
{
	if (!tty_in)
		return;
	struct termios t = cooked;
	t.c_iflag &= ~(ICRNL | IXON | ISTRIP | INLCR);
	t.c_lflag &= ~(ICANON | ECHO | ISIG | IEXTEN);
	t.c_cc[VMIN] = 1;
	t.c_cc[VTIME] = 0;
	tcsetattr(0, TCSANOW, &t);
}

static void cooked_mode(void)
{
	if (tty_in)
		tcsetattr(0, TCSANOW, &cooked);
}

static void quit(int status)
{
	if (tty_out)
		fputs("\033[?1049l", stdout);   /* the screen as it was */
	cooked_mode();
	fflush(stdout);
	exit(status);
}

static int read_byte(int timeout_ms)
{
	unsigned char c;
	if (timeout_ms >= 0 && tty_in) {
		struct pollfd p = { .fd = 0, .events = POLLIN };
		if (poll(&p, 1, timeout_ms) <= 0)
			return -1;
	}
	for (;;) {
		ssize_t n = read(0, &c, 1);
		if (n == 1)
			return c;
		if (n < 0 && errno == EINTR)
			continue;
		return K_EOF;
	}
}

/* A key: a byte, or one of K_* for the escape sequences of special keys. */
static int read_key(void)
{
	if (qhead < qtail)
		return queue[qhead++];
	int c = read_byte(-1);
	if (c != ESC || !tty_in)
		return c;
	int c1 = read_byte(30);
	if (c1 != '[' && c1 != 'O') {
		if (c1 >= 0) {
			queue[0] = c1;          /* (ESC, then a key) */
			qhead = 0;
			qtail = 1;
		}
		return ESC;
	}
	int c2 = read_byte(30);
	switch (c2) {
	case 'A': return K_UP;
	case 'B': return K_DOWN;
	case 'C': return K_RIGHT;
	case 'D': return K_LEFT;
	case 'H': return K_HOME;
	case 'F': return K_END;
	}
	if (c2 >= '0' && c2 <= '9') {
		int n = c2 - '0', c3;
		while ((c3 = read_byte(30)) >= '0' && c3 <= '9')
			n = n * 10 + c3 - '0';
		switch (n) {
		case 1: case 7: return K_HOME;
		case 3: return K_DEL;
		case 4: case 8: return K_END;
		case 5: return K_PGUP;
		case 6: return K_PGDN;
		}
	}
	return ESC;
}

static int get_key(void)
{
	int c = read_key();
	if (c == K_EOF)
		quit(modified ? 1 : 0);         /* (input ran out: as :q!) */
	if (recording) {
		if (nrec == rec_cap) {
			rec_cap = rec_cap ? 2 * rec_cap : 64;
			rec = xrealloc(rec, rec_cap * sizeof(*rec));
		}
		rec[nrec++] = c;
	}
	return c;
}

/* ------------------------------------------------------------ drawing */

struct out {
	char *s;
	size_t n, cap;
};

static void out_add(struct out *o, const char *s, size_t n)
{
	if (o->n + n > o->cap) {
		o->cap = 2 * (o->n + n) + 1024;
		o->s = xrealloc(o->s, o->cap);
	}
	memcpy(o->s + o->n, s, n);
	o->n += n;
}

static void out_str(struct out *o, const char *s)
{
	out_add(o, s, strlen(s));
}

/* How wide a byte shows at column col (UTF-8 continuation bytes: 0). */
static int width_at(unsigned char c, int col)
{
	if (c == '\t')
		return TABSTOP - col % TABSTOP;
	if (c < 32 || c == 127)
		return 2;
	if ((c & 0xc0) == 0x80)
		return 0;
	return 1;
}

static int gutter(void)
{
	return numbers ? 8 : 0;
}

static int text_cols(void)
{
	int w = cols - gutter();
	return w > 1 ? w : 1;
}

/* The column (from the line's start, unwrapped) of byte x of line y. */
static int column_of(size_t y, size_t x)
{
	int col = 0;
	for (size_t i = 0; i < x && i < lines[y].len; i++)
		col += width_at(lines[y].s[i], col);
	return col;
}

/* The byte of line y at (or just before) column col. */
static size_t byte_at_column(size_t y, int col)
{
	int c = 0;
	size_t i;
	for (i = 0; i < lines[y].len; i++) {
		int w = width_at(lines[y].s[i], c);
		if (c + w > col && w > 0)
			break;
		c += w;
	}
	return i;
}

/* Screen rows line y takes. */
static int line_rows(size_t y)
{
	int w = column_of(y, lines[y].len) + (inserting && y == cy);
	return w == 0 ? 1 : (w + text_cols() - 1) / text_cols();
}

static void get_size(void)
{
	struct winsize ws;
	if (tty_out && ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 1 && ws.ws_col > 8) {
		rows = ws.ws_row;
		cols = ws.ws_col;
	}
}

/* Keep the cursor's line on the screen. */
static void scroll(void)
{
	int text = rows - 1;
	if (cy < top)
		top = cy;
	if (cy - top > (size_t)text)
		top = cy - text;                /* (a line takes a row at least) */
	for (;;) {
		int used = 0;
		for (size_t y = top; y <= cy; y++)
			used += line_rows(y);
		if (used <= text || top == cy)
			break;
		top++;
	}
}

static void draw_status(struct out *o)
{
	char buf[512];
	out_str(o, "\033[K");
	if (message[0]) {
		out_add(o, message, strlen(message) < (size_t)cols - 1 ? strlen(message) : (size_t)cols - 1);
	} else if (inserting) {
		out_str(o, "-- INSERT --");
	} else {
		snprintf(buf, sizeof(buf), "%s%s", filename ? filename : "[No name]",
			 modified ? " [Modified]" : "");
		size_t n = strlen(buf);
		out_add(o, buf, n < (size_t)cols / 2 ? n : (size_t)cols / 2);
		snprintf(buf, sizeof(buf), "%zu,%d", cy + 1, column_of(cy, cx) + 1);
		int pad = cols - 20 - (int)(n < (size_t)cols / 2 ? n : (size_t)cols / 2);
		for (int i = 0; i < pad; i++)
			out_add(o, " ", 1);
		out_str(o, buf);
	}
}

static void draw(void)
{
	if (!tty_out)
		return;
	get_size();
	scroll();
	struct out o = { 0 };
	char buf[64];
	int text = rows - 1, tc = text_cols();
	int crow = 0, ccol = 0;
	size_t y = top;

	out_str(&o, "\033[?25l\033[H");
	for (int r = 0; r < text;) {
		if (y >= nlines) {
			out_str(&o, "\033[34m~\033[0m\033[K\r\n");
			r++;
			continue;
		}
		const struct line *l = &lines[y];
		int col = 0, rowcol = 0;
		size_t i = 0;
		bool first = true;
		do {
			if (numbers) {
				if (first)
					snprintf(buf, sizeof(buf), "\033[33m%6zu\033[0m  ", y + 1);
				else
					snprintf(buf, sizeof(buf), "        ");
				out_str(&o, buf);
			}
			first = false;
			rowcol = 0;
			while (i < l->len) {
				unsigned char c = l->s[i];
				int w = width_at(c, col);
				if (rowcol + w > tc && w > 0)
					break;
				if (y == cy && i == cx) {
					crow = r;
					ccol = rowcol;
				}
				if (c == '\t') {
					for (int k = 0; k < w; k++)
						out_add(&o, " ", 1);
				} else if (c < 32 || c == 127) {
					char ctl[16];
					snprintf(ctl, sizeof(ctl), "\033[36m^%c\033[0m", c == 127 ? '?' : c + '@');
					out_str(&o, ctl);
				} else {
					out_add(&o, (const char *)&c, 1);
				}
				col += w;
				rowcol += w;
				i++;
			}
			if (y == cy && cx >= l->len && i == l->len) {
				crow = r;
				ccol = rowcol < tc ? rowcol : tc - 1;
			}
			out_str(&o, "\033[K\r\n");
			r++;
		} while (i < l->len && r < text);
		y++;
	}
	draw_status(&o);
	snprintf(buf, sizeof(buf), "\033[%d;%dH\033[?25h", crow + 1, ccol + gutter() + 1);
	out_str(&o, buf);
	fwrite(o.s, 1, o.n, stdout);
	fflush(stdout);
	free(o.s);
}

/* -------------------------------------------------------------- motion */

static size_t line_end(size_t y)
{
	/* The last character (normal mode) or past it (inserting). */
	size_t len = lines[y].len;
	return inserting || len == 0 ? len : len - 1;
}

static void clamp(void)
{
	if (cy >= nlines)
		cy = nlines - 1;
	size_t end = line_end(cy);
	if (cx > end)
		cx = end;
	/* (not inside a UTF-8 character) */
	while (cx > 0 && cx < lines[cy].len && (lines[cy].s[cx] & 0xc0) == 0x80)
		cx--;
}

static size_t next_char(size_t y, size_t x)
{
	if (x < lines[y].len)
		x++;
	while (x < lines[y].len && (lines[y].s[x] & 0xc0) == 0x80)
		x++;
	return x;
}

static size_t prev_char(size_t y, size_t x)
{
	if (x > 0)
		x--;
	while (x > 0 && (lines[y].s[x] & 0xc0) == 0x80)
		x--;
	return x;
}

static int char_class(int c, bool big)
{
	if (c == ' ' || c == '\t' || c == '\0')
		return 0;
	if (big || isalnum(c) || c == '_' || c >= 0x80)
		return 1;
	return 2;
}

static int char_at(size_t y, size_t x)
{
	return x < lines[y].len ? (unsigned char)lines[y].s[x] : '\0';
}

/* w and W: the start of the next word (an empty line counts as one). */
static void word_forward(size_t *y, size_t *x, bool big)
{
	int cls = char_class(char_at(*y, *x), big);
	if (*x < lines[*y].len)
		while (*x < lines[*y].len && char_class(char_at(*y, *x), big) == cls && cls)
			(*x)++;
	for (;;) {
		if (*x >= lines[*y].len) {
			if (*y + 1 >= nlines)
				return;
			(*y)++;
			*x = 0;
			if (lines[*y].len == 0)
				return;
			continue;
		}
		if (char_class(char_at(*y, *x), big))
			return;
		(*x)++;
	}
}

/* b and B. */
static void word_back(size_t *y, size_t *x, bool big)
{
	for (;;) {
		if (*x == 0) {
			if (*y == 0)
				return;
			(*y)--;
			*x = lines[*y].len;
			if (*x == 0)
				return;
		}
		(*x)--;
		if (char_class(char_at(*y, *x), big))
			break;
	}
	int cls = char_class(char_at(*y, *x), big);
	while (*x > 0 && char_class(char_at(*y, *x - 1), big) == cls)
		(*x)--;
}

/* e and E. */
static void word_end(size_t *y, size_t *x, bool big)
{
	(*x)++;
	for (;;) {
		if (*x >= lines[*y].len) {
			if (*y + 1 >= nlines) {
				*x = lines[*y].len ? lines[*y].len - 1 : 0;
				return;
			}
			(*y)++;
			*x = 0;
			continue;
		}
		if (char_class(char_at(*y, *x), big))
			break;
		(*x)++;
	}
	int cls = char_class(char_at(*y, *x), big);
	while (*x + 1 < lines[*y].len && char_class(char_at(*y, *x + 1), big) == cls)
		(*x)++;
}

static size_t first_nonblank(size_t y)
{
	size_t x = 0;
	while (x < lines[y].len && (lines[y].s[x] == ' ' || lines[y].s[x] == '\t'))
		x++;
	return x;
}

/* f t F T: the nth ch after (before) *x on the line. */
static bool find_char(int how, int ch, int n, size_t *x)
{
	bool forward = how == 'f' || how == 't';
	size_t at = *x;
	for (int k = 0; k < n; k++) {
		size_t i = at;
		do {
			if (forward ? ++i >= lines[cy].len : i-- == 0)
				return false;
		} while ((unsigned char)lines[cy].s[i] != ch);
		at = i;
	}
	if (how == 't')
		at--;
	else if (how == 'T')
		at++;
	*x = at;
	return true;
}

/* ------------------------------------------------------------ search */

static bool search(const char *pattern, bool back, bool quiet)
{
	regex_t re;
	if (regcomp(&re, pattern, REG_NEWLINE) != 0) {
		snprintf(message, sizeof(message), "Bad pattern: %s", pattern);
		return false;
	}
	regmatch_t m;
	for (size_t k = 0; k <= nlines; k++) {
		size_t y;
		if (!back) {
			y = (cy + k) % nlines;
			size_t from = k == 0 ? next_char(cy, cx) : 0;
			if (k == 0 && from >= lines[y].len && lines[y].len)
				continue;
			if (from <= lines[y].len &&
			    regexec(&re, lines[y].s + from, 1, &m, from ? REG_NOTBOL : 0) == 0) {
				cy = y;
				cx = from + m.rm_so;
				regfree(&re);
				return true;
			}
		} else {
			y = (cy + nlines - k % nlines) % nlines;
			/* The last match before the cursor (on its line) or anywhere. */
			size_t limit = k == 0 ? cx : lines[y].len + 1;
			size_t off = 0, best = (size_t)-1;
			while (off <= lines[y].len &&
			       regexec(&re, lines[y].s + off, 1, &m, off ? REG_NOTBOL : 0) == 0) {
				size_t at = off + m.rm_so;
				if (at >= limit)
					break;
				best = at;
				off = at + 1;
			}
			if (best != (size_t)-1) {
				cy = y;
				cx = best;
				regfree(&re);
				return true;
			}
		}
	}
	regfree(&re);
	if (!quiet)
		snprintf(message, sizeof(message), "Pattern not found: %s", pattern);
	return false;
}

/* ----------------------------------------------------------- the register */

static void reg_clear(void)
{
	for (size_t i = 0; i < reg.n; i++)
		free(reg.l[i].s);
	free(reg.l);
	reg.l = NULL;
	reg.n = 0;
}

static void yank_lines(size_t from, size_t n)
{
	reg_clear();
	reg.l = copy_lines(from, n);
	reg.n = n;
	reg.linewise = true;
}

static void yank_chars(size_t y, size_t from, size_t to)
{
	reg_clear();
	reg.l = xrealloc(NULL, sizeof(*reg.l));
	reg.l[0] = make_line(lines[y].s + from, to - from);
	reg.n = 1;
	reg.linewise = false;
}

static void put(bool before, int n)
{
	if (!reg.n)
		return;
	if (reg.linewise) {
		size_t at = before ? cy : cy + 1;
		change_begin(cy, 1);
		for (int k = 0; k < n; k++) {
			for (size_t i = 0; i < reg.n; i++) {
				struct line l = make_line(reg.l[i].s, reg.l[i].len);
				lines_insert(at + i, &l, 1);
			}
		}
		change_end();
		cy = at;
		cx = first_nonblank(cy);
	} else {
		change_begin(cy, 1);
		size_t at = before || lines[cy].len == 0 ? cx : next_char(cy, cx);
		for (int k = 0; k < n; k++)
			insert_bytes(cy, at, reg.l[0].s, reg.l[0].len);
		change_end();
		cx = at + reg.l[0].len * n - (reg.l[0].len ? 1 : 0);
	}
}

/* ------------------------------------------------------------ editing */

static void start_insert(void)
{
	change_begin(cy, 1);
	insert_top = cy;
	inserting = true;
}

static void delete_lines(size_t from, size_t n)
{
	if (from + n > nlines)
		n = nlines - from;
	yank_lines(from, n);
	change_begin(from, n);
	lines_delete(from, n);
	keep_one();
	change_end();
	cy = from < nlines ? from : nlines - 1;
	cx = first_nonblank(cy);
}

static void join_lines(int n)
{
	if (cy + 1 >= nlines)
		return;
	change_begin(cy, n + 1);
	for (int k = 0; k < n && cy + 1 < nlines; k++) {
		struct line *a = &lines[cy];
		struct line *b = &lines[cy + 1];
		while (a->len && (a->s[a->len - 1] == ' ' || a->s[a->len - 1] == '\t'))
			a->len--;
		size_t skip = 0;
		while (skip < b->len && (b->s[skip] == ' ' || b->s[skip] == '\t'))
			skip++;
		size_t at = a->len;
		if (a->len && skip < b->len && b->s[skip] != ')')
			insert_bytes(cy, a->len, " ", 1);
		insert_bytes(cy, lines[cy].len, b->s + skip, b->len - skip);
		lines_delete(cy + 1, 1);
		cx = at;
	}
	change_end();
}

static void indent_lines(size_t from, size_t n, bool right)
{
	change_begin(from, n);
	for (size_t y = from; y < from + n && y < nlines; y++) {
		if (right) {
			if (lines[y].len)
				insert_bytes(y, 0, "\t", 1);
		} else if (lines[y].len && lines[y].s[0] == '\t') {
			delete_bytes(y, 0, 1);
		} else {
			size_t k = 0;
			while (k < TABSTOP && k < lines[y].len && lines[y].s[k] == ' ')
				k++;
			delete_bytes(y, 0, k);
		}
	}
	change_end();
	cy = from;
	cx = first_nonblank(cy);
}

static void insert_key(int c)
{
	switch (c) {
	case ESC:
		inserting = false;
		change_end();
		if (cx > 0)
			cx = prev_char(cy, cx);
		clamp();
		return;
	case '\r':
	case '\n': {
		struct line l = make_line(lines[cy].s + cx, lines[cy].len - cx);
		lines[cy].len = cx;
		lines[cy].s[cx] = '\0';
		/* The new line keeps the indent of this one. */
		size_t ind = first_nonblank(cy);
		if (ind > cx)
			ind = cx;
		struct line nl = make_line(lines[cy].s, ind);
		line_reserve(&nl, ind + l.len);
		memcpy(nl.s + ind, l.s, l.len + 1);
		nl.len = ind + l.len;
		free(l.s);
		lines_insert(cy + 1, &nl, 1);
		cy++;
		cx = ind;
		return;
	}
	case 127:
	case CTRL('h'):
		if (cx > 0) {
			size_t p = prev_char(cy, cx);
			delete_bytes(cy, p, cx - p);
			cx = p;
		} else if (cy > insert_top) {
			size_t at = lines[cy - 1].len;
			insert_bytes(cy - 1, at, lines[cy].s, lines[cy].len);
			lines_delete(cy, 1);
			cy--;
			cx = at;
		}
		return;
	case CTRL('w'): {
		size_t p = cx;
		while (p > 0 && char_class(char_at(cy, p - 1), false) == 0)
			p--;
		int cls = p ? char_class(char_at(cy, p - 1), false) : 0;
		while (p > 0 && char_class(char_at(cy, p - 1), false) == cls && cls)
			p--;
		delete_bytes(cy, p, cx - p);
		cx = p;
		return;
	}
	case K_LEFT:
		cx = prev_char(cy, cx);
		return;
	case K_RIGHT:
		cx = next_char(cy, cx);
		return;
	case K_UP:
	case K_DOWN:
		if ((c == K_UP && cy > insert_top) || (c == K_DOWN && cy + 1 < nlines)) {
			/* (out of the change's lines: it ends here) */
			int col = column_of(cy, cx);
			change_end();
			cy += c == K_UP ? -1 : 1;
			cx = byte_at_column(cy, col);
			change_begin(cy, 1);
			insert_top = cy;
		}
		return;
	case K_HOME:
		cx = 0;
		return;
	case K_END:
		cx = lines[cy].len;
		return;
	case K_DEL:
		if (cx < lines[cy].len)
			delete_bytes(cy, cx, next_char(cy, cx) - cx);
		return;
	default:
		if (c == '\t' || (c >= 32 && c < 256)) {
			char ch = c;
			insert_bytes(cy, cx, &ch, 1);
			cx++;
		}
	}
}

/* ------------------------------------------------------------ ex */

/* A line address at *p (1-based in the text; 0-based returned), or -1. */
static long address(const char **p)
{
	long n = -1;
	const char *s = *p;
	if (isdigit((unsigned char)*s)) {
		n = strtol(s, (char **)&s, 10) - 1;
	} else if (*s == '.') {
		n = cy;
		s++;
	} else if (*s == '$') {
		n = nlines - 1;
		s++;
	}
	while (*s == '+' || *s == '-') {
		char sign = *s++;
		long k = isdigit((unsigned char)*s) ? strtol(s, (char **)&s, 10) : 1;
		if (n < 0)
			n = cy;
		n += sign == '+' ? k : -k;
	}
	*p = s;
	return n;
}

/* :s/re/rep/[g] on lines [from, to]. */
static void substitute(const char *arg, size_t from, size_t to)
{
	char delim = *arg;
	if (!delim || isalnum((unsigned char)delim) || delim == '\\') {
		snprintf(message, sizeof(message), "Usage: s/pattern/replacement/[g]");
		return;
	}
	char *pat = strdup(arg + 1), *rep = NULL, *flags = NULL;
	for (char *q = pat; *q; q++) {
		if (*q == '\\' && q[1]) {
			q++;
		} else if (*q == delim) {
			*q = '\0';
			rep = q + 1;
			break;
		}
	}
	if (rep) {
		for (char *q = rep; *q; q++) {
			if (*q == '\\' && q[1]) {
				q++;
			} else if (*q == delim) {
				*q = '\0';
				flags = q + 1;
				break;
			}
		}
	}
	if (!rep)
		rep = "";
	bool global = flags && strchr(flags, 'g');
	if (!*pat && last_search) {
		free(pat);
		pat = strdup(last_search);
	}
	regex_t re;
	if (regcomp(&re, pat, REG_NEWLINE) != 0) {
		snprintf(message, sizeof(message), "Bad pattern: %s", pat);
		free(pat);
		return;
	}
	size_t count = 0;
	change_begin(from, to - from + 1);
	for (size_t y = from; y <= to && y < nlines; y++) {
		struct line *l = &lines[y];
		struct out o = { 0 };
		size_t off = 0;
		regmatch_t m[10];
		bool any = false;
		while (off <= l->len && regexec(&re, l->s + off, 10, m, off ? REG_NOTBOL : 0) == 0) {
			out_add(&o, l->s + off, m[0].rm_so);
			for (const char *r = rep; *r; r++) {
				if (*r == '&') {
					out_add(&o, l->s + off + m[0].rm_so, m[0].rm_eo - m[0].rm_so);
				} else if (*r == '\\' && r[1] >= '0' && r[1] <= '9') {
					int k = *++r - '0';
					if (m[k].rm_so >= 0)
						out_add(&o, l->s + off + m[k].rm_so, m[k].rm_eo - m[k].rm_so);
				} else if (*r == '\\' && r[1]) {
					r++;
					out_add(&o, r, 1);
				} else {
					out_add(&o, r, 1);
				}
			}
			any = true;
			count++;
			size_t adv = m[0].rm_eo;
			if (m[0].rm_eo == m[0].rm_so) {
				if (off + adv < l->len)
					out_add(&o, l->s + off + adv, 1);
				adv++;
			}
			off += adv;
			if (!global)
				break;
		}
		if (any) {
			if (off < l->len)
				out_add(&o, l->s + off, l->len - off);
			struct line nl = make_line(o.s ? o.s : "", o.n);
			free(l->s);
			*l = nl;
			cy = y;
		}
		free(o.s);
	}
	regfree(&re);
	if (count) {
		change_end();
		cx = first_nonblank(cy);
	} else {
		change_end();           /* (nothing changed: no undo step) */
		snprintf(message, sizeof(message), "Pattern not found: %s", pat);
	}
	free(pat);
}

static void shell_command(const char *cmd)
{
	cooked_mode();
	if (tty_out)
		fputs("\033[?1049l", stdout);
	fflush(stdout);
	int status = system(cmd);
	if (tty_in) {
		printf("\n[%s; press Enter]", WIFEXITED(status) && WEXITSTATUS(status) == 0 ?
						   "done" : "failed");
		fflush(stdout);
		raw_mode();
		int c;
		while ((c = read_key()) != '\r' && c != '\n' && c != K_EOF)
			;
	}
	if (tty_out)
		fputs("\033[?1049h", stdout);
	raw_mode();
}

static void ex_command(const char *line)
{
	const char *p = line;
	while (*p == ' ' || *p == ':')
		p++;
	long a = -1, b = -1;
	if (*p == '%') {
		a = 0;
		b = nlines - 1;
		p++;
	} else {
		a = address(&p);
		if (*p == ',') {
			p++;
			b = address(&p);
		}
	}
	bool ranged = a >= 0;
	if (b < 0)
		b = a;
	if (a < 0)
		a = b = cy;
	if (a >= (long)nlines)
		a = nlines - 1;
	if (b >= (long)nlines)
		b = nlines - 1;
	if (a < 0)
		a = 0;
	if (b < a) {
		long t = a;
		a = b;
		b = t;
	}
	while (*p == ' ')
		p++;
	char cmd[16];
	size_t n = 0;
	while (isalpha((unsigned char)*p) && n < sizeof(cmd) - 1)
		cmd[n++] = *p++;
	cmd[n] = '\0';
	bool bang = *p == '!';
	if (bang)
		p++;
	while (*p == ' ')
		p++;
	const char *arg = p;

	if (n == 0 && !bang && *arg == '\0') {
		if (ranged) {
			cy = b;
			cx = first_nonblank(cy);
		}
		return;
	}
	if (n == 0 && bang) {
		shell_command(arg);
		return;
	}
	if (!strcmp(cmd, "w") || !strcmp(cmd, "wq") || !strcmp(cmd, "x") || !strcmp(cmd, "write")) {
		const char *path = *arg ? arg : filename;
		if (!strcmp(cmd, "x") && !modified && !*arg)
			quit(0);
		if (!path) {
			snprintf(message, sizeof(message), "No file name");
			return;
		}
		size_t from = ranged ? (size_t)a : 0, to = ranged ? (size_t)b : nlines - 1;
		if (!save(path, from, to))
			return;
		if (!filename)
			filename = strdup(path);
		if (!ranged && !strcmp(path, filename))
			modified = false;
		if (cmd[1] == 'q' || cmd[0] == 'x')
			quit(0);
		return;
	}
	if (!strcmp(cmd, "q") || !strcmp(cmd, "quit")) {
		if (modified && !bang) {
			snprintf(message, sizeof(message), "Not written since the last change (:q! leaves anyway)");
			return;
		}
		quit(0);
	}
	if (!strcmp(cmd, "e") || !strcmp(cmd, "edit")) {
		if (modified && !bang) {
			snprintf(message, sizeof(message), "Not written since the last change (:e! leaves anyway)");
			return;
		}
		if (*arg) {
			free(filename);
			filename = strdup(arg);
		}
		if (!filename) {
			snprintf(message, sizeof(message), "No file name");
			return;
		}
		while (undos) {
			struct change *c = undos;
			undos = c->next;
			free_change(c);
		}
		load(filename);
		modified = false;
		cy = cx = top = 0;
		return;
	}
	if (!strcmp(cmd, "r") || !strcmp(cmd, "read")) {
		FILE *f = *arg ? fopen(arg, "r") : NULL;
		if (!f) {
			snprintf(message, sizeof(message), "%s: %s", *arg ? arg : "?", *arg ? strerror(errno) : "a file name is needed");
			return;
		}
		char *buf = NULL;
		size_t cap = 0, at = b + 1, k = 0;
		ssize_t len;
		change_begin(b, 1);
		while ((len = getline(&buf, &cap, f)) > 0) {
			if (buf[len - 1] == '\n')
				len--;
			struct line l = make_line(buf, len);
			lines_insert(at + k++, &l, 1);
		}
		free(buf);
		fclose(f);
		change_end();
		cy = at < nlines ? at : nlines - 1;
		cx = 0;
		snprintf(message, sizeof(message), "\"%s\" %zu lines", arg, k);
		return;
	}
	if (!strcmp(cmd, "d") || !strcmp(cmd, "delete")) {
		delete_lines(a, b - a + 1);
		return;
	}
	if (!strcmp(cmd, "s") || !strcmp(cmd, "substitute")) {
		substitute(arg, a, b);
		return;
	}
	if (!strcmp(cmd, "set")) {
		if (!strcmp(arg, "nu") || !strcmp(arg, "number"))
			numbers = true;
		else if (!strcmp(arg, "nonu") || !strcmp(arg, "nonumber"))
			numbers = false;
		else
			snprintf(message, sizeof(message), "Unknown option: %s", arg);
		return;
	}
	snprintf(message, sizeof(message), "Not an editor command: %s", line);
}

/* Read a line on the status line, after the prompt character; NULL if abandoned. */
static char *prompt_line(char first)
{
	static char buf[1024];
	size_t n = 0;
	for (;;) {
		if (tty_out) {
			printf("\033[%d;1H\033[K%c%.*s", rows, first, (int)n, buf);
			fflush(stdout);
		}
		int c = get_key();
		if (c == ESC)
			return NULL;
		if (c == '\r' || c == '\n')
			break;
		if (c == 127 || c == CTRL('h')) {
			if (n == 0)
				return NULL;
			n--;
			continue;
		}
		if (c == CTRL('u')) {
			n = 0;
			continue;
		}
		if (c >= 32 && c < 256 && n < sizeof(buf) - 1)
			buf[n++] = c;
		else if (c == '\t' && n < sizeof(buf) - 1)
			buf[n++] = '\t';
	}
	buf[n] = '\0';
	return buf;
}

/* ------------------------------------------------------------ normal mode */

/*
 * A motion from the cursor, n times: where it goes in *y, *x.  linewise:
 * an operator takes whole lines; inclusive: it takes the character at
 * the end too.  False if c is not a motion (or goes nowhere).
 */
static bool motion(int c, int n, bool counted, size_t *y, size_t *x, bool *linewise,
		   bool *inclusive)
{
	*y = cy;
	*x = cx;
	*linewise = false;
	*inclusive = false;
	switch (c) {
	case 'h': case K_LEFT: case 127: case CTRL('h'):
		for (int k = 0; k < n; k++)
			*x = prev_char(*y, *x);
		return true;
	case 'l': case K_RIGHT: case ' ':
		for (int k = 0; k < n && *x < lines[*y].len; k++)
			*x = next_char(*y, *x);
		return true;
	case 'j': case K_DOWN: case CTRL('n'): case '+': case '\r': case '\n':
		*linewise = true;
		*y = cy + n < nlines ? cy + n : nlines - 1;
		if (c == '+' || c == '\r' || c == '\n')
			*x = first_nonblank(*y);
		return true;
	case 'k': case K_UP: case CTRL('p'): case '-':
		*linewise = true;
		*y = cy >= (size_t)n ? cy - n : 0;
		if (c == '-')
			*x = first_nonblank(*y);
		return true;
	case '0': case K_HOME:
		*x = 0;
		return true;
	case '^':
		*x = first_nonblank(*y);
		return true;
	case '$': case K_END:
		*y = cy + n - 1 < nlines ? cy + n - 1 : nlines - 1;
		*x = lines[*y].len;
		*inclusive = false;
		return true;
	case 'w': case 'W':
		for (int k = 0; k < n; k++)
			word_forward(y, x, c == 'W');
		return true;
	case 'b': case 'B':
		for (int k = 0; k < n; k++)
			word_back(y, x, c == 'B');
		return true;
	case 'e': case 'E':
		for (int k = 0; k < n; k++)
			word_end(y, x, c == 'E');
		*inclusive = true;
		return true;
	case 'G':
		*linewise = true;
		*y = counted ? (size_t)n - 1 < nlines ? (size_t)n - 1 : nlines - 1 : nlines - 1;
		*x = first_nonblank(*y);
		return true;
	case 'H':
		*linewise = true;
		*y = top + n - 1 < nlines ? top + n - 1 : nlines - 1;
		*x = first_nonblank(*y);
		return true;
	case 'L': case 'M': {
		size_t last = top;
		int used = 0;
		while (last + 1 < nlines && used + line_rows(last) < rows - 1)
			used += line_rows(last++);
		*linewise = true;
		*y = c == 'M' ? top + (last - top) / 2 : last;
		*x = first_nonblank(*y);
		return true;
	}
	case 'f': case 't': case 'F': case 'T': case ';': case ',': {
		int how = c, ch;
		if (c == ';' || c == ',') {
			if (!last_find)
				return false;
			how = last_find;
			ch = last_find_char;
			if (c == ',')
				how = how == 'f' ? 'F' : how == 'F' ? 'f' : how == 't' ? 'T' : 't';
		} else {
			ch = get_key();
			last_find = c;
			last_find_char = ch;
		}
		*inclusive = how == 'f' || how == 't';
		return find_char(how, ch, n, x);
	}
	case 'n': case 'N': {
		if (!last_search)
			return false;
		size_t sy = cy, sx = cx;
		bool ok = false;
		for (int k = 0; k < n; k++)
			ok = search(last_search, c == 'n' ? search_back : !search_back, false);
		*y = cy;
		*x = cx;
		cy = sy;
		cx = sx;
		return ok;
	}
	}
	return false;
}

static void set_cursor(size_t y, size_t x, bool vertical)
{
	if (vertical) {
		if (want < 0)
			want = column_of(cy, cx);
		cy = y;
		cx = byte_at_column(cy, want);
	} else {
		cy = y;
		cx = x;
		want = -1;
	}
	clamp();
}

/* d, c, y, <, > on count whole lines from 'from'; true if a change. */
static bool line_operator(int op, size_t from, size_t count)
{
	if (from + count > nlines)
		count = nlines - from;
	switch (op) {
	case 'y':
		yank_lines(from, count);
		cy = from;
		if (count > 1)
			snprintf(message, sizeof(message), "%zu lines yanked", count);
		return false;
	case '<':
	case '>':
		indent_lines(from, count, op == '>');
		return true;
	case 'c': {
		/* (The lines become one, empty but for the first one's indent.) */
		yank_lines(from, count);
		change_begin(from, count);
		lines_delete(from + 1, count - 1);
		size_t ind = first_nonblank(from);
		delete_bytes(from, ind, lines[from].len - ind);
		cy = from;
		cx = ind;
		insert_top = cy;
		inserting = true;
		return true;
	}
	default:
		delete_lines(from, count);
		return true;
	}
}

/* d, c, y, <, > with a motion (or doubled: lines); true if a change. */
static bool operator(int op, int n)
{
	int c = get_key(), m = 1;
	bool counted = false;
	if (isdigit(c) && c != '0') {
		m = 0;
		while (isdigit(c)) {
			m = m * 10 + c - '0';
			c = get_key();
		}
		counted = true;
	}
	n *= m;
	if (c == op)
		return line_operator(op, cy, n);
	size_t y, x;
	bool linewise, inclusive;
	if (op == 'c' && (c == 'w' || c == 'W') && char_class(char_at(cy, cx), c == 'W'))
		c = c == 'w' ? 'e' : 'E';       /* (cw changes the word, as ce does) */
	if (!motion(c, n, counted, &y, &x, &linewise, &inclusive))
		return false;
	if (linewise)
		return y < cy ? line_operator(op, y, cy - y + 1) : line_operator(op, cy, y - cy + 1);
	/* Within the line (a motion to another line goes to this one's end). */
	if (y != cy)
		x = y > cy ? lines[cy].len : 0;
	size_t from = x < cx ? x : cx, to = x < cx ? cx : x;
	if (inclusive && to < lines[cy].len)
		to = next_char(cy, to);
	if (op == '<' || op == '>') {
		indent_lines(cy, 1, op == '>');
		return true;
	}
	yank_chars(cy, from, to);
	if (op == 'y') {
		cx = from;
		return false;
	}
	change_begin(cy, 1);
	delete_bytes(cy, from, to - from);
	cx = from;
	if (op == 'c') {
		insert_top = cy;
		inserting = true;
	} else {
		change_end();
		clamp();
	}
	return true;
}

static void begin_recording(void)
{
	nrec = 0;
	recording = true;
}

/* The command just done was a change: what it typed is what . repeats. */
static void keep_recording(void)
{
	recording = false;
	free(dot);
	dot = rec;
	ndot = nrec;
	rec = NULL;
	nrec = rec_cap = 0;
}

/* One normal-mode command; true if it was a change (for .). */
static bool normal(int c)
{
	int n = 0;
	bool counted = false;
	while (isdigit(c) && (c != '0' || counted)) {
		n = n * 10 + c - '0';
		counted = true;
		c = get_key();
	}
	if (!counted)
		n = 1;
	size_t y, x;
	bool linewise, inclusive;

	switch (c) {
	case ESC:
		return false;
	case 'i':
		start_insert();
		return true;
	case 'a':
		start_insert();
		cx = next_char(cy, cx);
		return true;
	case 'I':
		start_insert();
		cx = first_nonblank(cy);
		return true;
	case 'A':
		start_insert();
		cx = lines[cy].len;
		return true;
	case 'o':
	case 'O': {
		change_begin(cy, 1);
		size_t ind = first_nonblank(cy);
		struct line l = make_line(lines[cy].s, ind);
		size_t at = c == 'o' ? cy + 1 : cy;
		lines_insert(at, &l, 1);
		cy = at;
		cx = ind;
		insert_top = cy;
		inserting = true;
		return true;
	}
	case 'x':
	case K_DEL:
	case 'X':
	case 's': {
		if (lines[cy].len == 0) {
			if (c == 's')
				start_insert();
			return c == 's';
		}
		size_t from = cx, to = cx;
		if (c == 'X') {
			for (int k = 0; k < n && from > 0; k++)
				from = prev_char(cy, from);
		} else {
			for (int k = 0; k < n && to < lines[cy].len; k++)
				to = next_char(cy, to);
		}
		if (from == to)
			return false;
		yank_chars(cy, from, to);
		change_begin(cy, 1);
		delete_bytes(cy, from, to - from);
		cx = from;
		if (c == 's') {
			insert_top = cy;
			inserting = true;
		} else {
			change_end();
			clamp();
		}
		return true;
	}
	case 'D':
	case 'C':
		yank_chars(cy, cx, lines[cy].len);
		change_begin(cy, 1);
		delete_bytes(cy, cx, lines[cy].len - cx);
		if (c == 'C') {
			insert_top = cy;
			inserting = true;
		} else {
			change_end();
			clamp();
		}
		return true;
	case 'S':
		return line_operator('c', cy, n);
	case 'd':
	case 'c':
	case 'y':
	case '<':
	case '>':
		return operator(c, n);
	case 'Y':
		yank_lines(cy, cy + n <= nlines ? (size_t)n : nlines - cy);
		return false;
	case 'p':
	case 'P':
		put(c == 'P', n);
		return true;
	case 'J':
		join_lines(n > 1 ? n - 1 : 1);
		return true;
	case 'r': {
		int ch = get_key();
		if (ch == ESC || lines[cy].len == 0)
			return false;
		change_begin(cy, 1);
		if (ch == '\r') {
			delete_bytes(cy, cx, 1);
			struct line l = make_line(lines[cy].s + cx, lines[cy].len - cx);
			lines[cy].len = cx;
			lines_insert(cy + 1, &l, 1);
			cy++;
			cx = 0;
		} else {
			for (int k = 0; k < n && cx + k < lines[cy].len; k++)
				lines[cy].s[cx + k] = ch;
			cx += n - 1;
		}
		change_end();
		clamp();
		return true;
	}
	case '~':
		change_begin(cy, 1);
		for (int k = 0; k < n && cx < lines[cy].len; k++) {
			char *ch = &lines[cy].s[cx];
			*ch = isupper((unsigned char)*ch) ? tolower((unsigned char)*ch)
							   : toupper((unsigned char)*ch);
			cx++;
		}
		change_end();
		clamp();
		return true;
	case 'u':
		for (int k = 0; k < n; k++)
			undo(&undos, &redos);
		clamp();
		return false;
	case CTRL('r'):
		for (int k = 0; k < n; k++)
			undo(&redos, &undos);
		clamp();
		return false;
	case '.':
		recording = false;
		if (qhead == qtail)
			qhead = qtail = 0;
		for (int k = 0; k < n; k++)
			for (size_t i = 0; i < ndot && qtail < sizeof(queue) / sizeof(queue[0]); i++)
				queue[qtail++] = dot[i];
		return false;
	case '/':
	case '?': {
		char *pat = prompt_line(c);
		if (!pat)
			return false;
		if (*pat) {
			free(last_search);
			last_search = strdup(pat);
		}
		search_back = c == '?';
		if (last_search && search(last_search, search_back, false))
			want = -1;
		return false;
	}
	case ':': {
		char *line = prompt_line(':');
		if (line)
			ex_command(line);
		return false;
	}
	case 'Z': {
		int c2 = get_key();
		if (c2 == 'Z')
			ex_command("x");
		else if (c2 == 'Q')
			quit(0);
		return false;
	}
	case 'g':
		if (get_key() == 'g') {
			y = counted && (size_t)n <= nlines ? (size_t)n - 1 : counted ? nlines - 1 : 0;
			set_cursor(y, first_nonblank(y), false);
		}
		return false;
	case CTRL('g'):
		snprintf(message, sizeof(message), "\"%s\"%s %zu lines, line %zu",
			 filename ? filename : "[No name]", modified ? " [Modified]" : "",
			 nlines, cy + 1);
		return false;
	case CTRL('l'):
		if (tty_out)
			fputs("\033[2J", stdout);
		return false;
	case CTRL('f'):
	case K_PGDN:
	case CTRL('d'):
	case CTRL('b'):
	case K_PGUP:
	case CTRL('u'): {
		int page = rows - 2 > 1 ? rows - 2 : 1;
		int by = c == CTRL('d') || c == CTRL('u') ? page / 2 : page;
		by *= n;
		if (c == CTRL('f') || c == K_PGDN || c == CTRL('d')) {
			cy = cy + by < nlines ? cy + by : nlines - 1;
			top = top + by < nlines ? top + by : top;
		} else {
			cy = cy > (size_t)by ? cy - by : 0;
			top = top > (size_t)by ? top - by : 0;
		}
		cx = first_nonblank(cy);
		return false;
	}
	}
	if (motion(c, n, counted, &y, &x, &linewise, &inclusive)) {
		bool vertical = linewise && (c == 'j' || c == 'k' || c == K_UP || c == K_DOWN ||
					     c == CTRL('n') || c == CTRL('p'));
		set_cursor(y, x, vertical);
		if (c == '$' || c == K_END)
			want = 1 << 30;
		return false;
	}
	return false;
}

/* ------------------------------------------------------------ main */

static void on_signal(int sig)
{
	quit(128 + sig);
}

int main(int argc, char **argv)
{
	const char *start = NULL;
	int i = 1;

	if (i < argc && argv[i][0] == '+') {
		start = argv[i] + 1;
		i++;
	}
	if (i + 1 < argc || (i < argc && argv[i][0] == '-' && argv[i][1])) {
		fprintf(stderr, "usage: vi [+line | +/pattern] [file]\n");
		return 2;
	}
	tty_in = isatty(0);
	tty_out = tty_in && isatty(1);
	if (tty_in)
		tcgetattr(0, &cooked);
	signal(SIGTERM, on_signal);
	signal(SIGHUP, on_signal);

	if (i < argc) {
		filename = strdup(argv[i]);
		load(filename);
	} else {
		keep_one();
	}
	if (start) {
		if (*start == '/') {
			free(last_search);
			last_search = strdup(start + 1);
			cy = nlines - 1;
			cx = lines[cy].len;
			search(last_search, false, false);
		} else if (*start) {
			long n = atol(start);
			cy = n > 0 && (size_t)n <= nlines ? (size_t)n - 1 : nlines - 1;
		} else {
			cy = nlines - 1;
		}
	}
	raw_mode();
	if (tty_out)
		fputs("\033[?1049h", stdout);   /* a screen of our own */

	for (;;) {
		clamp();
		draw();
		if (!inserting)
			begin_recording();      /* (a command's keys, for .) */
		int c = get_key();
		message[0] = '\0';
		if (inserting) {
			insert_key(c);
			if (!inserting)
				keep_recording();
			continue;
		}
		bool changed = normal(c);
		if (inserting)
			continue;               /* (recording until ESC) */
		if (changed)
			keep_recording();
		else
			recording = false;
	}
}
