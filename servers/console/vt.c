/*
 * The terminal emulator: a grid of character cells for each terminal,
 * a subset of ANSI escape sequences, and a renderer that redraws only
 * the rows that changed of the terminal on the screen.  The others keep
 * their cells, and are drawn whole when they are shown (vt_show).
 *
 * Framebuffer memory is mapped write-combining, which makes writes fast
 * and reads very slow, so the screen is never read back: scrolling
 * moves cells and redraws rows.  Rows are rendered into a RAM buffer
 * and copied out in one sequential burst.  What was drawn is kept as a
 * band of pixel rows (vt_damage), for a screen that is shown only when
 * told what changed (a graphics card's buffer).
 *
 * The screen may change (vt_init again): the terminals keep what fits
 * of each row, and the rows down to the cursor's, as many as fit.
 *
 * Supported: printable characters, \r \n \b \t, ESC[ n A/B/C/D (cursor
 * moves), H/f (position), J (erase display), K (erase line), m (SGR:
 * 0, 1, 7, 22, 27, 30-37, 39, 40-47, 49, 90-97, 100-107).
 */
#include <limits.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include "../../sys/dev/wsfont/wsfont.h"
#include "vt.h"

struct cell {
	uint8_t ch;
	uint8_t attr;               /* fg in bits 0-3, bg in bits 4-7 */
};

#define ATTR(fg, bg) ((uint8_t)((fg) | (bg) << 4))
#define DEFAULT_ATTR ATTR(7, 0)
#define MAX_PARAMS 8
#define MAX_VTS    8

/* VGA palette. */
static const uint8_t palette[16][3] = {
	{ 0x00, 0x00, 0x00 }, { 0xaa, 0x00, 0x00 }, { 0x00, 0xaa, 0x00 }, { 0xaa, 0x55, 0x00 },
	{ 0x00, 0x00, 0xaa }, { 0xaa, 0x00, 0xaa }, { 0x00, 0xaa, 0xaa }, { 0xaa, 0xaa, 0xaa },
	{ 0x55, 0x55, 0x55 }, { 0xff, 0x55, 0x55 }, { 0x55, 0xff, 0x55 }, { 0xff, 0xff, 0x55 },
	{ 0x55, 0x55, 0xff }, { 0xff, 0x55, 0xff }, { 0x55, 0xff, 0xff }, { 0xff, 0xff, 0xff },
};

static struct fb fb;
static uint32_t colors[16];         /* palette in framebuffer pixel format */
static uint32_t *rowbuf;            /* one rendered text row */
static int cols, rows;

struct vt {
	struct cell *cells;
	uint8_t *dirty;             /* one flag per row */
	int cx, cy;                 /* cursor */
	int drawn_cy;               /* row where the cursor was last drawn */
	uint8_t attr;
	int fg, bg;                 /* colors (SGR) */
	bool bold, reverse;
	/* Escape sequence parser. */
	enum { S_NORMAL, S_ESC, S_CSI } state;
	int params[MAX_PARAMS], nparams;
	bool private_mode;
	/* A UTF-8 character coming. */
	uint32_t uc;
	int ubytes;                 /* bytes of it still to come */
};

static struct vt *shown;            /* the one on the screen */
static struct vt *vts[MAX_VTS];     /* all of them */
static int nvts;
static int damage_top = INT_MAX, damage_bottom;   /* pixel rows drawn: [top, bottom) */

/* v's cells, as they are to be ncols by nrows (above). */
static void move_cells(const struct vt *v, struct cell *to, int ncols, int nrows)
{
	int skip = v->cy >= nrows ? v->cy - nrows + 1 : 0;
	int n = cols < ncols ? cols : ncols;
	for (int i = 0; i < ncols * nrows; i++)
		to[i] = (struct cell){ ' ', DEFAULT_ATTR };
	for (int y = skip; y < rows && y - skip < nrows; y++)
		memcpy(&to[(y - skip) * ncols], &v->cells[y * cols], n * sizeof(*to));
}

int vt_init(const struct fb *f)
{
	int ncols = f->width / FONT_WIDTH, nrows = f->height / FONT_HEIGHT;
	uint32_t *nrowbuf = malloc(f->width * FONT_HEIGHT * sizeof(uint32_t));
	struct cell *cells[MAX_VTS] = { 0 };
	uint8_t *dirty[MAX_VTS] = { 0 };
	bool ok = nrowbuf && ncols > 0 && nrows > 0;

	/* All the memory first: the terminals change together, or not at all. */
	for (int i = 0; i < nvts && ok; i++)
		ok = (cells[i] = malloc(ncols * nrows * sizeof(struct cell))) &&
		     (dirty[i] = malloc(nrows));
	if (!ok) {
		for (int i = 0; i < nvts; i++)
			free(cells[i]), free(dirty[i]);
		free(nrowbuf);
		return -1;
	}
	for (int i = 0; i < nvts; i++) {
		struct vt *v = vts[i];
		move_cells(v, cells[i], ncols, nrows);
		if (v->cy >= nrows)
			v->cy = nrows - 1;
		if (v->cx >= ncols)
			v->cx = ncols - 1;
		free(v->cells);
		free(v->dirty);
		v->cells = cells[i];
		v->dirty = dirty[i];
		memset(v->dirty, 1, nrows);
		v->drawn_cy = -1;
	}
	free(rowbuf);
	rowbuf = nrowbuf;
	damage_top = INT_MAX;           /* (the old screen's) */
	damage_bottom = 0;
	fb = *f;
	cols = ncols;
	rows = nrows;
	for (int i = 0; i < 16; i++)
		colors[i] = (uint32_t)palette[i][0] << fb.red_shift |
			    (uint32_t)palette[i][1] << fb.green_shift |
			    (uint32_t)palette[i][2] << fb.blue_shift;
	return 0;
}

struct vt *vt_new(void)
{
	if (nvts == MAX_VTS)
		return NULL;
	struct vt *v = calloc(1, sizeof(*v));
	if (!v || !(v->cells = calloc(cols * rows, sizeof(*v->cells))) ||
	    !(v->dirty = calloc(rows, 1))) {
		if (v)
			free(v->cells);
		free(v);
		return NULL;
	}
	v->attr = DEFAULT_ATTR;
	v->fg = 7;
	v->drawn_cy = -1;
	for (int i = 0; i < cols * rows; i++)
		v->cells[i] = (struct cell){ ' ', DEFAULT_ATTR };
	memset(v->dirty, 1, rows);
	if (!shown)
		shown = v;
	return vts[nvts++] = v;
}

void vt_show(struct vt *v)
{
	shown = v;
	if (!v)
		return;                 /* (the screen is someone else's) */
	memset(v->dirty, 1, rows);
	vt_flush(v);
}

void vt_size(int *c, int *r)
{
	*c = cols;
	*r = rows;
}

bool vt_damage(int *top, int *bottom)
{
	if (damage_top >= damage_bottom)
		return false;
	*top = damage_top;
	*bottom = damage_bottom;
	damage_top = INT_MAX;
	damage_bottom = 0;
	return true;
}

/* ------------------------------------------------------------- rendering */

static void render_row(struct vt *v, int y)
{
	const struct cell *row = &v->cells[y * cols];

	for (int x = 0; x < cols; x++) {
		uint8_t a = row[x].attr;
		if (y == v->cy && x == v->cx)
			a = (a >> 4) | (a << 4);        /* the cursor: inverse video */
		uint32_t fg = colors[a & 15], bg = colors[a >> 4];
		const unsigned char *glyph = spleen8x16[row[x].ch];
		uint32_t *p = rowbuf + x * FONT_WIDTH;
		for (int gy = 0; gy < FONT_HEIGHT; gy++, p += fb.width) {
			unsigned bits = glyph[gy];
			for (int gx = 0; gx < FONT_WIDTH; gx++)
				p[gx] = bits & (0x80 >> gx) ? fg : bg;
		}
	}
	uint8_t *dst = fb.base + (size_t)y * FONT_HEIGHT * fb.pitch;
	for (int gy = 0; gy < FONT_HEIGHT; gy++)
		memcpy(dst + gy * fb.pitch, rowbuf + gy * fb.width, cols * FONT_WIDTH * 4);
	if (y * FONT_HEIGHT < damage_top)
		damage_top = y * FONT_HEIGHT;
	if ((y + 1) * FONT_HEIGHT > damage_bottom)
		damage_bottom = (y + 1) * FONT_HEIGHT;
}

void vt_flush(struct vt *v)
{
	if (v != shown)
		return;                 /* (drawn whole when shown) */
	if (v->drawn_cy >= 0 && v->drawn_cy < rows)
		v->dirty[v->drawn_cy] = 1;    /* erase the old cursor */
	v->dirty[v->cy] = 1;
	for (int y = 0; y < rows; y++) {
		if (v->dirty[y]) {
			render_row(v, y);
			v->dirty[y] = 0;
		}
	}
	v->drawn_cy = v->cy;
}

/* ----------------------------------------------------------- cell grid */

static void clear_cells(struct vt *v, int from, int to)
{
	for (int i = from; i < to; i++)
		v->cells[i] = (struct cell){ ' ', v->attr };
	for (int y = from / cols; y <= (to - 1) / cols && y < rows; y++)
		v->dirty[y] = 1;
}

static void scroll_up(struct vt *v)
{
	memmove(v->cells, v->cells + cols, (rows - 1) * cols * sizeof(*v->cells));
	clear_cells(v, (rows - 1) * cols, rows * cols);
	memset(v->dirty, 1, rows);
}

static void newline(struct vt *v)
{
	v->cx = 0;
	if (++v->cy == rows) {
		scroll_up(v);
		v->cy = rows - 1;
	}
}

/* A character in a cell: the font has Latin-1; others show as '?'. */
static void put(struct vt *v, uint32_t c)
{
	if (v->cx == cols)
		newline(v);
	v->cells[v->cy * cols + v->cx] = (struct cell){ c <= 0xff ? (uint8_t)c : '?', v->attr };
	v->dirty[v->cy] = 1;
	v->cx++;
}

static void update_attr(struct vt *v)
{
	int fg = v->bold && v->fg < 8 ? v->fg + 8 : v->fg;
	v->attr = v->reverse ? ATTR(v->bg, fg) : ATTR(fg, v->bg);
}

/* Select Graphic Rendition: colors and video attributes. */
static void sgr(struct vt *v)
{
	if (v->nparams == 0)
		v->params[v->nparams++] = 0;
	for (int i = 0; i < v->nparams; i++) {
		int p = v->params[i];
		if (p == 0) {
			v->fg = 7, v->bg = 0, v->bold = v->reverse = false;
		} else if (p == 1) {
			v->bold = true;
		} else if (p == 22) {
			v->bold = false;
		} else if (p == 7) {
			v->reverse = true;
		} else if (p == 27) {
			v->reverse = false;
		} else if (p >= 30 && p <= 37) {
			v->fg = p - 30;
		} else if (p == 39) {
			v->fg = 7;
		} else if (p >= 40 && p <= 47) {
			v->bg = p - 40;
		} else if (p == 49) {
			v->bg = 0;
		} else if (p >= 90 && p <= 97) {
			v->fg = p - 90 + 8;
		} else if (p >= 100 && p <= 107) {
			v->bg = p - 100 + 8;
		}
	}
	update_attr(v);
}

static int param(struct vt *v, int i, int def)
{
	return i < v->nparams && v->params[i] > 0 ? v->params[i] : def;
}

static void csi(struct vt *v, char final)
{
	int n = param(v, 0, 1);

	if (v->private_mode)
		return;                 /* e.g. cursor visibility: ignored */
	switch (final) {
	case 'A': v->cy = v->cy - n < 0 ? 0 : v->cy - n; break;
	case 'B': v->cy = v->cy + n >= rows ? rows - 1 : v->cy + n; break;
	case 'C': v->cx = v->cx + n >= cols ? cols - 1 : v->cx + n; break;
	case 'D': v->cx = v->cx - n < 0 ? 0 : v->cx - n; break;
	case 'G': v->cx = param(v, 0, 1) - 1; break;
	case 'H':
	case 'f':
		v->cy = param(v, 0, 1) - 1;
		v->cx = param(v, 1, 1) - 1;
		break;
	case 'J': {
		int mode = v->nparams ? v->params[0] : 0;
		int pos = v->cy * cols + v->cx;
		if (mode == 0)
			clear_cells(v, pos, rows * cols);
		else if (mode == 1)
			clear_cells(v, 0, pos + 1);
		else
			clear_cells(v, 0, rows * cols);
		break;
	}
	case 'K': {
		int mode = v->nparams ? v->params[0] : 0;
		int start = v->cy * cols;
		if (mode == 0)
			clear_cells(v, start + v->cx, start + cols);
		else if (mode == 1)
			clear_cells(v, start, start + v->cx + 1);
		else
			clear_cells(v, start, start + cols);
		break;
	}
	case 'm':
		sgr(v);
		break;
	}
	/* Keep the cursor on the screen. */
	if (v->cx < 0) v->cx = 0;
	if (v->cx >= cols) v->cx = cols - 1;
	if (v->cy < 0) v->cy = 0;
	if (v->cy >= rows) v->cy = rows - 1;
}

/* A byte of text, in UTF-8. */
static void utf8(struct vt *v, char ch)
{
	unsigned char c = ch;
	if (v->ubytes && (c & 0xc0) == 0x80) {
		v->uc = v->uc << 6 | (c & 0x3f);
		if (--v->ubytes == 0)
			put(v, v->uc);
		return;
	}
	v->ubytes = 0;          /* (a character cut short is dropped) */
	if (c >= 0xc0 && c < 0xf8) {
		v->ubytes = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : 1;
		v->uc = c & (0x3f >> v->ubytes);
	} else if (c >= 0x20 && c < 0x80) {
		put(v, c);
	}
}

void vt_write(struct vt *v, const char *buf, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		char c = buf[i];
		switch (v->state) {
		case S_NORMAL:
			switch (c) {
			case '\n': newline(v); break;
			case '\r': v->cx = 0; break;
			case '\b': if (v->cx > 0) v->cx--; break;
			case '\t': do put(v, ' '); while (v->cx % 8 && v->cx < cols); break;
			case '\033': v->state = S_ESC; break;
			case '\a': break;
			default:
				utf8(v, c);
				break;
			}
			break;
		case S_ESC:
			if (c == '[') {
				v->state = S_CSI;
				v->nparams = 0;
				v->params[0] = 0;
				v->private_mode = false;
			} else {
				v->state = S_NORMAL;   /* unsupported escape */
			}
			break;
		case S_CSI:
			if (c >= '0' && c <= '9') {
				if (v->nparams == 0)
					v->nparams = 1;
				v->params[v->nparams - 1] = v->params[v->nparams - 1] * 10 + (c - '0');
			} else if (c == ';') {
				if (v->nparams == 0)
					v->nparams = 1;
				if (v->nparams < MAX_PARAMS)
					v->params[v->nparams++] = 0;
			} else if (c == '?') {
				v->private_mode = true;
			} else if (c >= 0x40 && c <= 0x7e) {
				csi(v, c);
				v->state = S_NORMAL;
			}
			break;
		}
	}
}
