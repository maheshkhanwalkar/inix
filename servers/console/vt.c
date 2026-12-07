/*
 * The terminal emulator: a grid of character cells, a subset of ANSI
 * escape sequences, and a renderer that redraws only the rows that
 * changed.
 *
 * Framebuffer memory is mapped write-combining, which makes writes fast
 * and reads very slow, so the screen is never read back: scrolling
 * moves cells and redraws rows.  Rows are rendered into a RAM buffer
 * and copied out in one sequential burst.
 *
 * Supported: printable characters, \r \n \b \t, ESC[ n A/B/C/D (cursor
 * moves), H/f (position), J (erase display), K (erase line), m (SGR:
 * 0, 1, 7, 22, 27, 30-37, 39, 40-47, 49, 90-97, 100-107).
 */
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

/* VGA palette. */
static const uint8_t palette[16][3] = {
	{ 0x00, 0x00, 0x00 }, { 0xaa, 0x00, 0x00 }, { 0x00, 0xaa, 0x00 }, { 0xaa, 0x55, 0x00 },
	{ 0x00, 0x00, 0xaa }, { 0xaa, 0x00, 0xaa }, { 0x00, 0xaa, 0xaa }, { 0xaa, 0xaa, 0xaa },
	{ 0x55, 0x55, 0x55 }, { 0xff, 0x55, 0x55 }, { 0x55, 0xff, 0x55 }, { 0xff, 0xff, 0x55 },
	{ 0x55, 0x55, 0xff }, { 0xff, 0x55, 0xff }, { 0x55, 0xff, 0xff }, { 0xff, 0xff, 0xff },
};

static struct fb fb;
static uint32_t colors[16];         /* palette in framebuffer pixel format */
static struct cell *cells;
static uint8_t *dirty;              /* one flag per row */
static uint32_t *rowbuf;            /* one rendered text row */
static int cols, rows;
static int cx, cy;                  /* cursor */
static int drawn_cy = -1;           /* row where the cursor was last drawn */
static uint8_t attr = DEFAULT_ATTR;
static bool bold, reverse;

/* Escape sequence parser. */
static enum { S_NORMAL, S_ESC, S_CSI } state;
static int params[MAX_PARAMS], nparams;
static bool private_mode;

int vt_init(const struct fb *f)
{
	fb = *f;
	cols = fb.width / FONT_WIDTH;
	rows = fb.height / FONT_HEIGHT;
	cells = calloc(cols * rows, sizeof(*cells));
	dirty = calloc(rows, 1);
	rowbuf = malloc(fb.width * FONT_HEIGHT * sizeof(uint32_t));
	if (!cells || !dirty || !rowbuf)
		return -1;
	for (int i = 0; i < 16; i++)
		colors[i] = (uint32_t)palette[i][0] << fb.red_shift |
			    (uint32_t)palette[i][1] << fb.green_shift |
			    (uint32_t)palette[i][2] << fb.blue_shift;
	for (int i = 0; i < cols * rows; i++)
		cells[i] = (struct cell){ ' ', DEFAULT_ATTR };
	memset(dirty, 1, rows);
	return 0;
}

void vt_size(int *c, int *r)
{
	*c = cols;
	*r = rows;
}

/* ------------------------------------------------------------- rendering */

static void render_row(int y)
{
	const struct cell *row = &cells[y * cols];

	for (int x = 0; x < cols; x++) {
		uint8_t a = row[x].attr;
		if (y == cy && x == cx)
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
}

void vt_flush(void)
{
	if (drawn_cy >= 0 && drawn_cy < rows)
		dirty[drawn_cy] = 1;    /* erase the old cursor */
	dirty[cy] = 1;
	for (int y = 0; y < rows; y++) {
		if (dirty[y]) {
			render_row(y);
			dirty[y] = 0;
		}
	}
	drawn_cy = cy;
}

/* ----------------------------------------------------------- cell grid */

static void clear_cells(int from, int to)
{
	for (int i = from; i < to; i++)
		cells[i] = (struct cell){ ' ', attr };
	for (int y = from / cols; y <= (to - 1) / cols && y < rows; y++)
		dirty[y] = 1;
}

static void scroll_up(void)
{
	memmove(cells, cells + cols, (rows - 1) * cols * sizeof(*cells));
	clear_cells((rows - 1) * cols, rows * cols);
	memset(dirty, 1, rows);
}

static void newline(void)
{
	cx = 0;
	if (++cy == rows) {
		scroll_up();
		cy = rows - 1;
	}
}

static void put(char c)
{
	if (cx == cols)
		newline();
	cells[cy * cols + cx] = (struct cell){ (uint8_t)c, attr };
	dirty[cy] = 1;
	cx++;
}

static void update_attr(int fg, int bg)
{
	if (bold && fg < 8)
		fg += 8;
	attr = reverse ? ATTR(bg, fg) : ATTR(fg, bg);
}

/* Select Graphic Rendition: colors and video attributes. */
static void sgr(void)
{
	static int fg = 7, bg = 0;

	if (nparams == 0)
		params[nparams++] = 0;
	for (int i = 0; i < nparams; i++) {
		int p = params[i];
		if (p == 0) {
			fg = 7, bg = 0, bold = reverse = false;
		} else if (p == 1) {
			bold = true;
		} else if (p == 22) {
			bold = false;
		} else if (p == 7) {
			reverse = true;
		} else if (p == 27) {
			reverse = false;
		} else if (p >= 30 && p <= 37) {
			fg = p - 30;
		} else if (p == 39) {
			fg = 7;
		} else if (p >= 40 && p <= 47) {
			bg = p - 40;
		} else if (p == 49) {
			bg = 0;
		} else if (p >= 90 && p <= 97) {
			fg = p - 90 + 8;
		} else if (p >= 100 && p <= 107) {
			bg = p - 100 + 8;
		}
	}
	update_attr(fg, bg);
}

static int param(int i, int def)
{
	return i < nparams && params[i] > 0 ? params[i] : def;
}

static void csi(char final)
{
	int n = param(0, 1);

	if (private_mode)
		return;                 /* e.g. cursor visibility: ignored */
	switch (final) {
	case 'A': cy = cy - n < 0 ? 0 : cy - n; break;
	case 'B': cy = cy + n >= rows ? rows - 1 : cy + n; break;
	case 'C': cx = cx + n >= cols ? cols - 1 : cx + n; break;
	case 'D': cx = cx - n < 0 ? 0 : cx - n; break;
	case 'G': cx = param(0, 1) - 1; break;
	case 'H':
	case 'f':
		cy = param(0, 1) - 1;
		cx = param(1, 1) - 1;
		break;
	case 'J': {
		int mode = nparams ? params[0] : 0;
		int pos = cy * cols + cx;
		if (mode == 0)
			clear_cells(pos, rows * cols);
		else if (mode == 1)
			clear_cells(0, pos + 1);
		else
			clear_cells(0, rows * cols);
		break;
	}
	case 'K': {
		int mode = nparams ? params[0] : 0;
		int start = cy * cols;
		if (mode == 0)
			clear_cells(start + cx, start + cols);
		else if (mode == 1)
			clear_cells(start, start + cx + 1);
		else
			clear_cells(start, start + cols);
		break;
	}
	case 'm':
		sgr();
		break;
	}
	/* Keep the cursor on the screen. */
	if (cx < 0) cx = 0;
	if (cx >= cols) cx = cols - 1;
	if (cy < 0) cy = 0;
	if (cy >= rows) cy = rows - 1;
}

void vt_write(const char *buf, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		char c = buf[i];
		switch (state) {
		case S_NORMAL:
			switch (c) {
			case '\n': newline(); break;
			case '\r': cx = 0; break;
			case '\b': if (cx > 0) cx--; break;
			case '\t': do put(' '); while (cx % 8 && cx < cols); break;
			case '\033': state = S_ESC; break;
			case '\a': break;
			default:
				if ((unsigned char)c >= 0x20)
					put(c);
				break;
			}
			break;
		case S_ESC:
			if (c == '[') {
				state = S_CSI;
				nparams = 0;
				params[0] = 0;
				private_mode = false;
			} else {
				state = S_NORMAL;   /* unsupported escape */
			}
			break;
		case S_CSI:
			if (c >= '0' && c <= '9') {
				if (nparams == 0)
					nparams = 1;
				params[nparams - 1] = params[nparams - 1] * 10 + (c - '0');
			} else if (c == ';') {
				if (nparams == 0)
					nparams = 1;
				if (nparams < MAX_PARAMS)
					params[nparams++] = 0;
			} else if (c == '?') {
				private_mode = true;
			} else if (c >= 0x40 && c <= 0x7e) {
				csi(c);
				state = S_NORMAL;
			}
			break;
		}
	}
}
