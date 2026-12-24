/*
 * term's screen: what a program writes to a terminal, as cells.
 *
 * The escape sequences are a subset of xterm's: what full-screen
 * programs use.  Control characters \b \t \r \n (which, as on the
 * console, also returns the cursor: our terminals do not add \r), BEL;
 * ESC 7 8 (save, restore) D E M (index, next line, reverse index) c
 * (reset); CSI @ A-H J K L M P S T X d f m (SGR: bold, underline,
 * reverse, the 16 and 256 colors and RGB) n (status, cursor position)
 * c (attributes) r (scrolling region) s u, and modes 7 (wrap), ?1
 * (cursor keys), ?25 (cursor), ?1049 (the other screen); OSC 0 and 2
 * (the title).  Others are taken and ignored.
 *
 * What goes off the top of the main screen is kept (HISTORY lines) to
 * scroll back to.  Characters are one cell each.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "screen.h"

#define HISTORY         1000

static const struct cell blank_cell = { 0, COLOR_DEFAULT, COLOR_DEFAULT, 0 };

struct screen *screen_new(int cols, int rows)
{
	struct screen *s = calloc(1, sizeof(*s));
	if (!s)
		return NULL;
	s->pen = blank_cell;
	s->cursor_on = s->autowrap = true;
	screen_resize(s, cols, rows);
	if (!s->cells) {
		free(s);
		return NULL;
	}
	return s;
}

void screen_free(struct screen *s)
{
	free(s->cells);
	free(s->alt_save);
	free(s->dirty);
	free(s->hist);
	free(s);
}

static void touch(struct screen *s, int y0, int y1)
{
	for (int y = y0 < 0 ? 0 : y0; y <= y1 && y < s->rows; y++)
		s->dirty[y] = 1;
}

static void fill(struct cell *c, size_t n, struct cell with)
{
	with.ch = 0;
	for (size_t i = 0; i < n; i++)
		c[i] = with;
}

/* (Blanks take the pen's background, as xterm's do.) */
static struct cell blank(const struct screen *s)
{
	struct cell c = blank_cell;
	c.bg = s->pen.attr & ATTR_REVERSE ? s->pen.fg : s->pen.bg;
	return c;
}

/* A copy of grid (oc x or) at cols x rows, the bottom kept if it is shorter. */
static struct cell *regrid(const struct cell *grid, int oc, int or, int cols, int rows,
			   int keep_from)
{
	struct cell *n = malloc((size_t)cols * rows * sizeof(*n));
	if (!n)
		return NULL;
	fill(n, (size_t)cols * rows, blank_cell);
	for (int y = 0; grid && y < rows && keep_from + y < or; y++)
		memcpy(n + (size_t)y * cols, grid + (size_t)(keep_from + y) * oc,
		       (oc < cols ? oc : cols) * sizeof(*n));
	return n;
}

void screen_resize(struct screen *s, int cols, int rows)
{
	cols = cols < 2 ? 2 : cols > 1000 ? 1000 : cols;
	rows = rows < 2 ? 2 : rows > 500 ? 500 : rows;
	/* Rows that no longer fit go: those above the cursor first. */
	int from = s->cells && s->cy >= rows ? s->cy - rows + 1 : 0;
	struct cell *cells = regrid(s->cells, s->cols, s->rows, cols, rows, from);
	struct cell *alt = s->alt_save ? regrid(s->alt_save, s->cols, s->rows, cols, rows, 0) : NULL;
	uint8_t *dirty = calloc(rows, 1);
	struct cell *hist = s->hist && s->hist_cols == cols ? s->hist
			  : calloc((size_t)HISTORY * cols, sizeof(*hist));
	if (!cells || !dirty || !hist || (s->alt_save && !alt)) {
		free(cells);
		free(alt);
		free(dirty);
		if (hist != s->hist)
			free(hist);
		return;                         /* (stays as it was) */
	}
	if (hist != s->hist) {                  /* (history kept: cut or widened) */
		for (int i = 0; s->hist && i < s->hist_len; i++) {
			const struct cell *o = s->hist + (size_t)((s->hist_first + i) % HISTORY) *
						     s->hist_cols;
			struct cell *line = hist + (size_t)i * cols;
			fill(line, cols, blank_cell);
			memcpy(line, o, (s->hist_cols < cols ? s->hist_cols : cols) * sizeof(*o));
		}
		s->hist_first = 0;
		free(s->hist);
	}
	free(s->cells);
	free(s->alt_save);
	free(s->dirty);
	s->cells = cells;
	s->alt_save = alt;
	s->dirty = dirty;
	s->hist = hist;
	s->hist_cols = cols;
	s->cols = cols;
	s->rows = rows;
	s->cy -= from;
	s->cx = s->cx >= cols ? cols - 1 : s->cx;
	s->cy = s->cy < 0 ? 0 : s->cy >= rows ? rows - 1 : s->cy;
	s->top = 0;
	s->bottom = rows - 1;
	s->wrap_next = false;
	s->view = 0;
	touch(s, 0, rows - 1);
}

const struct cell *screen_row(const struct screen *s, int y)
{
	if (y < s->view) {
		int i = s->hist_len - s->view + y;
		return s->hist + (size_t)((s->hist_first + i) % HISTORY) * s->hist_cols;
	}
	return s->cells + (size_t)(y - s->view) * s->cols;
}

const struct cell *screen_line(const struct screen *s, long line)
{
	if (line >= s->gone)
		return line - s->gone < s->rows ? s->cells + (size_t)(line - s->gone) * s->cols : NULL;
	long i = line - (s->gone - s->hist_len);
	return i < 0 ? NULL : s->hist + (size_t)((s->hist_first + i) % HISTORY) * s->hist_cols;
}

void screen_scroll_view(struct screen *s, int n)
{
	int v = s->view + n;
	v = v < 0 ? 0 : v > s->hist_len ? s->hist_len : v;
	if (v != s->view) {
		s->view = v;
		touch(s, 0, s->rows - 1);
	}
}

/* ------------------------------------------------------------ the grid */

static struct cell *at(struct screen *s, int x, int y)
{
	return s->cells + (size_t)y * s->cols + x;
}

static void keep_line(struct screen *s, const struct cell *line)
{
	int i = (s->hist_first + s->hist_len) % HISTORY;
	if (s->hist_len == HISTORY)
		s->hist_first = (s->hist_first + 1) % HISTORY;
	else
		s->hist_len++;
	memcpy(s->hist + (size_t)i * s->hist_cols, line, s->cols * sizeof(*line));
	s->gone++;
	if (s->view)                            /* (what is looked at stays put) */
		screen_scroll_view(s, 1);
}

/* Scroll rows top..bottom up (n > 0) or down by n. */
static void scroll(struct screen *s, int top, int bottom, int n)
{
	int h = bottom - top + 1;
	if (n > h)
		n = h;
	if (n < -h)
		n = -h;
	size_t w = s->cols;
	if (n > 0) {
		if (top == 0 && !s->alt_save)   /* off the main screen: kept */
			for (int y = 0; y < n; y++)
				keep_line(s, at(s, 0, y));
		memmove(at(s, 0, top), at(s, 0, top + n), (h - n) * w * sizeof(struct cell));
		fill(at(s, 0, bottom - n + 1), n * w, blank(s));
	} else if (n < 0) {
		n = -n;
		memmove(at(s, 0, top + n), at(s, 0, top), (h - n) * w * sizeof(struct cell));
		fill(at(s, 0, top), n * w, blank(s));
	}
	touch(s, top, bottom);
}

static void line_feed(struct screen *s)
{
	s->wrap_next = false;
	if (s->cy == s->bottom)
		scroll(s, s->top, s->bottom, 1);
	else if (s->cy < s->rows - 1)
		s->cy++;
}

static void reverse_index(struct screen *s)
{
	if (s->cy == s->top)
		scroll(s, s->top, s->bottom, -1);
	else if (s->cy > 0)
		s->cy--;
}

static void put(struct screen *s, uint32_t ch)
{
	if (s->wrap_next) {
		s->cx = 0;
		line_feed(s);
	}
	*at(s, s->cx, s->cy) = s->pen;
	at(s, s->cx, s->cy)->ch = ch;
	touch(s, s->cy, s->cy);
	if (s->cx == s->cols - 1)
		s->wrap_next = s->autowrap;
	else
		s->cx++;
}

static void erase(struct screen *s, int x0, int y0, int x1, int y1)
{
	size_t from = (size_t)y0 * s->cols + x0, to = (size_t)y1 * s->cols + x1;
	if (to > from)
		fill(s->cells + from, to - from, blank(s));
	touch(s, y0, y1);
}

static void move_to(struct screen *s, int x, int y)
{
	s->cx = x < 0 ? 0 : x >= s->cols ? s->cols - 1 : x;
	s->cy = y < 0 ? 0 : y >= s->rows ? s->rows - 1 : y;
	s->wrap_next = false;
}

static void other_screen(struct screen *s, bool on)
{
	size_t n = (size_t)s->cols * s->rows;
	if (on && !s->alt_save) {
		if (!(s->alt_save = malloc(n * sizeof(struct cell))))
			return;
		memcpy(s->alt_save, s->cells, n * sizeof(struct cell));
		fill(s->cells, n, blank_cell);
		s->saved.cx = s->cx, s->saved.cy = s->cy, s->saved.pen = s->pen;
	} else if (!on && s->alt_save) {
		memcpy(s->cells, s->alt_save, n * sizeof(struct cell));
		free(s->alt_save);
		s->alt_save = NULL;
		move_to(s, s->saved.cx, s->saved.cy);
		s->pen = s->saved.pen;
	}
	touch(s, 0, s->rows - 1);
}

static void reset(struct screen *s)
{
	other_screen(s, false);
	s->pen = blank_cell;
	s->cursor_on = s->autowrap = true;
	s->app_cursor = false;
	s->top = 0;
	s->bottom = s->rows - 1;
	erase(s, 0, 0, 0, s->rows);
	move_to(s, 0, 0);
}

/* ------------------------------------------------------------ sequences */

static int param(const struct screen *s, int i, int def)
{
	return i < s->nparams && s->params[i] > 0 ? s->params[i] : def;
}

static uint32_t color256(const struct screen *s, int *i)
{
	if (*i + 1 < s->nparams && s->params[*i + 1] == 5 && *i + 2 < s->nparams) {
		*i += 2;
		return s->params[*i] & 0xff;
	}
	if (*i + 1 < s->nparams && s->params[*i + 1] == 2 && *i + 4 < s->nparams) {
		*i += 4;
		return COLOR_RGB | (s->params[*i - 2] & 0xff) << 16 |
		       (s->params[*i - 1] & 0xff) << 8 | (s->params[*i] & 0xff);
	}
	return COLOR_DEFAULT;
}

static void sgr(struct screen *s)
{
	if (s->nparams == 0)
		s->params[s->nparams++] = 0;
	for (int i = 0; i < s->nparams; i++) {
		int p = s->params[i];
		struct cell *c = &s->pen;
		if (p == 0)
			*c = blank_cell;
		else if (p == 1)
			c->attr |= ATTR_BOLD;
		else if (p == 4)
			c->attr |= ATTR_UNDERLINE;
		else if (p == 7)
			c->attr |= ATTR_REVERSE;
		else if (p == 22)
			c->attr &= ~ATTR_BOLD;
		else if (p == 24)
			c->attr &= ~ATTR_UNDERLINE;
		else if (p == 27)
			c->attr &= ~ATTR_REVERSE;
		else if (p >= 30 && p <= 37)
			c->fg = p - 30;
		else if (p == 38)
			c->fg = color256(s, &i);
		else if (p == 39)
			c->fg = COLOR_DEFAULT;
		else if (p >= 40 && p <= 47)
			c->bg = p - 40;
		else if (p == 48)
			c->bg = color256(s, &i);
		else if (p == 49)
			c->bg = COLOR_DEFAULT;
		else if (p >= 90 && p <= 97)
			c->fg = p - 90 + 8;
		else if (p >= 100 && p <= 107)
			c->bg = p - 100 + 8;
	}
}

static void mode(struct screen *s, bool on)
{
	for (int i = 0; i < s->nparams; i++) {
		int p = s->params[i];
		if (s->private != '?') {
			continue;               /* (insert mode and the like: not done) */
		} else if (p == 1) {
			s->app_cursor = on;
		} else if (p == 7) {
			s->autowrap = on;
		} else if (p == 25) {
			s->cursor_on = on;
			touch(s, s->cy, s->cy);
		} else if (p == 1049 || p == 47 || p == 1047) {
			other_screen(s, on);
		}
	}
}

static void reply(struct screen *s, const char *fmt, int a, int b)
{
	char buf[32];
	int n = snprintf(buf, sizeof(buf), fmt, a, b);
	if (s->reply && n > 0)
		s->reply(buf, n, s->arg);
}

static void csi(struct screen *s, char final)
{
	int n = param(s, 0, 1), cols = s->cols;
	struct cell *row = at(s, 0, s->cy);

	if (s->private && s->private != '?')
		return;                         /* (> = ... : not ours) */
	switch (final) {
	case '@':                               /* insert blanks */
		n = n > cols - s->cx ? cols - s->cx : n;
		memmove(row + s->cx + n, row + s->cx, (cols - s->cx - n) * sizeof(*row));
		fill(row + s->cx, n, blank(s));
		touch(s, s->cy, s->cy);
		break;
	case 'A': move_to(s, s->cx, s->cy - n < s->top && s->cy >= s->top ? s->top : s->cy - n); break;
	case 'B': move_to(s, s->cx, s->cy + n > s->bottom && s->cy <= s->bottom ? s->bottom
										 : s->cy + n); break;
	case 'C': move_to(s, s->cx + n, s->cy); break;
	case 'D': move_to(s, s->cx - n, s->cy); break;
	case 'E': move_to(s, 0, s->cy + n); break;
	case 'F': move_to(s, 0, s->cy - n); break;
	case 'G': move_to(s, n - 1, s->cy); break;
	case 'd': move_to(s, s->cx, n - 1); break;
	case 'H':
	case 'f': move_to(s, param(s, 1, 1) - 1, n - 1); break;
	case 'J': {
		int how = s->nparams ? s->params[0] : 0;
		if (how == 0)
			erase(s, s->cx, s->cy, 0, s->rows);
		else if (how == 1)
			erase(s, 0, 0, s->cx + 1, s->cy);
		else if (how == 2 || how == 3)
			erase(s, 0, 0, 0, s->rows);
		break;
	}
	case 'K': {
		int how = s->nparams ? s->params[0] : 0;
		if (how == 0)
			erase(s, s->cx, s->cy, cols, s->cy);
		else if (how == 1)
			erase(s, 0, s->cy, s->cx + 1, s->cy);
		else
			erase(s, 0, s->cy, cols, s->cy);
		break;
	}
	case 'L':                               /* insert lines */
		if (s->cy >= s->top && s->cy <= s->bottom)
			scroll(s, s->cy, s->bottom, -n);
		break;
	case 'M':                               /* delete lines */
		if (s->cy >= s->top && s->cy <= s->bottom)
			scroll(s, s->cy, s->bottom, n);
		break;
	case 'P':                               /* delete characters */
		n = n > cols - s->cx ? cols - s->cx : n;
		memmove(row + s->cx, row + s->cx + n, (cols - s->cx - n) * sizeof(*row));
		fill(row + cols - n, n, blank(s));
		touch(s, s->cy, s->cy);
		break;
	case 'S': scroll(s, s->top, s->bottom, n); break;
	case 'T': scroll(s, s->top, s->bottom, -n); break;
	case 'X':                               /* erase characters */
		erase(s, s->cx, s->cy, s->cx + n > cols ? cols : s->cx + n, s->cy);
		break;
	case 'm': sgr(s); break;
	case 'h': mode(s, true); break;
	case 'l': mode(s, false); break;
	case 'n':
		if (param(s, 0, 0) == 5)
			reply(s, "\033[0n", 0, 0);
		else if (param(s, 0, 0) == 6)
			reply(s, "\033[%d;%dR", s->cy + 1, s->cx + 1);
		break;
	case 'c':
		if (!s->private)
			reply(s, "\033[?6c", 0, 0);     /* a VT102 */
		break;
	case 'r': {
		int top = n - 1, bottom = param(s, 1, s->rows) - 1;
		if (bottom >= s->rows)
			bottom = s->rows - 1;
		if (top < bottom) {
			s->top = top;
			s->bottom = bottom;
			move_to(s, 0, 0);
		}
		break;
	}
	case 's': s->saved.cx = s->cx, s->saved.cy = s->cy, s->saved.pen = s->pen; break;
	case 'u': move_to(s, s->saved.cx, s->saved.cy); s->pen = s->saved.pen; break;
	}
}

static void osc(struct screen *s)
{
	s->osc[s->osc_len] = '\0';
	if ((s->osc[0] == '0' || s->osc[0] == '2') && s->osc[1] == ';' && s->title)
		s->title(s->osc + 2, s->arg);
}

static void esc(struct screen *s, char c)
{
	s->state = S_TEXT;
	switch (c) {
	case '[':
		s->state = S_CSI;
		s->nparams = 0;
		s->private = 0;
		memset(s->params, 0, sizeof(s->params));
		break;
	case ']':
		s->state = S_OSC;
		s->osc_len = 0;
		break;
	case '(': case ')': case '*': case '+':
		s->state = S_CHARSET;           /* (one more byte, ignored) */
		break;
	case '7': s->saved.cx = s->cx, s->saved.cy = s->cy, s->saved.pen = s->pen; break;
	case '8': move_to(s, s->saved.cx, s->saved.cy); s->pen = s->saved.pen; break;
	case 'D': line_feed(s); break;
	case 'E': s->cx = 0; line_feed(s); break;
	case 'M': reverse_index(s); break;
	case 'c': reset(s); break;
	}
}

static void text(struct screen *s, unsigned char c)
{
	if (s->ubytes && (c & 0xc0) == 0x80) {
		s->uc = s->uc << 6 | (c & 0x3f);
		if (--s->ubytes == 0)
			put(s, s->uc >= 0xa0 ? s->uc : 0xfffd);
		return;
	}
	if (s->ubytes) {
		s->ubytes = 0;
		put(s, 0xfffd);                 /* (a character cut short) */
	}
	switch (c) {
	case '\a':
		break;
	case '\b':
		move_to(s, s->cx - 1, s->cy);
		break;
	case '\t':
		move_to(s, (s->cx / 8 + 1) * 8, s->cy);
		break;
	case '\n': case '\v': case '\f':
		s->cx = 0;
		line_feed(s);
		break;
	case '\r':
		move_to(s, 0, s->cy);
		break;
	case '\033':
		s->state = S_ESC;
		break;
	default:
		if (c >= 0xc2 && c < 0xf5) {
			s->ubytes = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : 1;
			s->uc = c & (0x3f >> s->ubytes);
		} else if (c >= 0x20 && c < 0x7f) {
			put(s, c);
		} else if (c >= 0x80) {
			put(s, 0xfffd);
		}
		break;
	}
}

void screen_write(struct screen *s, const char *buf, size_t len)
{
	int old_cx = s->cx, old_cy = s->cy;

	for (size_t i = 0; i < len; i++) {
		unsigned char c = buf[i];
		switch (s->state) {
		case S_TEXT:
			text(s, c);
			break;
		case S_ESC:
			esc(s, c);
			break;
		case S_CHARSET:
			s->state = S_TEXT;
			break;
		case S_CSI:
			if (c >= '0' && c <= '9') {
				if (!s->nparams)
					s->nparams = 1;
				int *p = &s->params[s->nparams - 1];
				*p = *p > 100000 ? *p : *p * 10 + (c - '0');
			} else if (c == ';' || c == ':') {
				if (!s->nparams)
					s->nparams = 1;
				if (s->nparams < (int)(sizeof(s->params) / sizeof(s->params[0])))
					s->nparams++;
			} else if (c >= 0x3c && c <= 0x3f) {
				s->private = c;
			} else if (c >= 0x40 && c <= 0x7e) {
				csi(s, c);
				s->state = S_TEXT;
			} else if (c == '\033') {
				s->state = S_ESC;       /* (cut short) */
			} else if (c < 0x20) {
				text(s, c);             /* (control characters act within) */
			}
			break;
		case S_OSC:
			if (c == '\a') {
				osc(s);
				s->state = S_TEXT;
			} else if (c == '\033') {
				s->state = S_OSC_ESC;
			} else if (s->osc_len < sizeof(s->osc) - 1) {
				s->osc[s->osc_len++] = c;
			}
			break;
		case S_OSC_ESC:                 /* ESC \ ends it */
			osc(s);
			s->state = S_TEXT;
			if (c != '\\')
				esc(s, c);
			break;
		}
	}
	if (s->cx != old_cx || s->cy != old_cy) {       /* (where the cursor was, and is) */
		touch(s, old_cy, old_cy);
		touch(s, s->cy, s->cy);
	}
}
