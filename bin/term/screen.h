/* term's screen: a grid of cells, and what escape sequences do to it (screen.c). */
#ifndef _TERM_SCREEN_H_
#define _TERM_SCREEN_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* A color: one of the 256 (xterm's), RGB, or the default. */
#define COLOR_RGB       0x01000000u     /* | 0xrrggbb */
#define COLOR_DEFAULT   0x02000000u

#define ATTR_BOLD       0x01
#define ATTR_UNDERLINE  0x02
#define ATTR_REVERSE    0x04

struct cell {
	uint32_t ch;                    /* a character; 0: blank */
	uint32_t fg, bg;
	uint8_t attr;
};

struct screen {
	int cols, rows;
	struct cell *cells;             /* rows x cols: what is shown, less scrolling back */
	struct cell *alt_save;          /* the main screen, while the other is in use */
	uint8_t *dirty;                 /* a flag a row: drawn again */

	/* Lines gone off the top, a ring of HISTORY lines of hist_cols cells. */
	struct cell *hist;
	int hist_cols, hist_len, hist_first;
	int view;                       /* lines scrolled back (0: none) */
	long gone;                      /* lines ever gone into it (see screen_line) */

	/* The cursor, and the cell to put there. */
	int cx, cy;
	bool wrap_next;                 /* at the last column: the next character wraps */
	struct cell pen;
	struct { int cx, cy; struct cell pen; } saved;
	int top, bottom;                /* the scrolling region (rows, inclusive) */
	bool cursor_on, app_cursor, autowrap;

	/* Escape sequences. */
	enum { S_TEXT, S_ESC, S_CSI, S_OSC, S_OSC_ESC, S_CHARSET } state;
	int params[16], nparams;
	char private;                   /* ? > ...: the sequence's first character, if not a digit */
	char osc[256];
	size_t osc_len;
	uint32_t uc;                    /* a UTF-8 character coming */
	int ubytes;

	/* What the screen says back. */
	void (*reply)(const char *s, size_t len, void *arg);
	void (*title)(const char *s, void *arg);
	void *arg;
};

struct screen *screen_new(int cols, int rows);
void screen_free(struct screen *s);
void screen_resize(struct screen *s, int cols, int rows);
void screen_write(struct screen *s, const char *buf, size_t len);

/* What row y of the window shows (scrolled back or not). */
const struct cell *screen_row(const struct screen *s, int y);

/*
 * Lines by a number that stays theirs as they go off the top: the
 * window's row y is line screen_top(s) + y.  screen_line is NULL for a
 * line gone from the history, or not yet come.
 */
static inline long screen_top(const struct screen *s) { return s->gone - s->view; }
const struct cell *screen_line(const struct screen *s, long line);

/* Scroll back (n > 0) or forward through what went off the top. */
void screen_scroll_view(struct screen *s, int n);

#endif
