/*
 * term: a terminal in a window.
 *
 *   term [-l] [-s size] [command [arg ...]]
 *
 * Runs a command (by default the user's shell) on a pseudo-terminal,
 * shows what it writes (screen.c says what escape sequences do), and
 * types what is typed in the window.  It ends when the command does.
 * -l runs login, for the display's login window (init keeps one there,
 * see gui(8)); -s gives the font's size in pixels.
 *
 * The font is DejaVu Sans Mono.  Shift-Page Up and Page Down, or the
 * mouse wheel, scroll back through what went off the top; typing
 * scrolls back down.
 *
 * Dragging with the mouse selects; Ctrl-Shift-C copies what is selected,
 * and Ctrl-Shift-V, Shift-Insert or the middle button paste (as typed,
 * a line end as Enter).
 */
#include <errno.h>
#include <fcntl.h>
#include <pty.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <inix/gui.h>
#include <inix/input.h>
#include <inix/kbd.h>
#include <inix/server.h>
#include <inix/spawn.h>
#include <inix/sys/spawn.h>
#include "screen.h"

#define PAD     4                       /* around the cells, in pixels */

/* Colors 0 to 15, and the defaults (as the display's frames go). */
static const uint32_t palette[16] = {
	0x3b4252, 0xbf616a, 0xa3be8c, 0xebcb8b, 0x81a1c1, 0xb48ead, 0x88c0d0, 0xe5e9f0,
	0x616e88, 0xd57780, 0xb5d09c, 0xf0d59c, 0x94b3d1, 0xc49fbf, 0x9fd0dc, 0xeceff4,
};
#define DEFAULT_FG      0xd8dee9
#define DEFAULT_BG      0x2e3440
#define CURSOR          0xd8dee9

static struct gui *gui;
static struct gui_window *window;
static struct screen *scr;
static const struct font *font, *bold_font;
static int cell_w, cell_h;
static int master = -1;
static bool focused = true;

/*
 * The selection: from one place to another, a place being a line (see
 * screen_line) and the gap before a column (cols: after the last).
 */
struct place { long line; int col; };
static struct place sel_from, sel_to;   /* as dragged: either way round */
static bool selecting;                  /* the button is down */

static bool before(struct place a, struct place b)
{
	return a.line < b.line || (a.line == b.line && a.col < b.col);
}

/* The selection in order; false if it is empty. */
static bool selection(struct place *a, struct place *b)
{
	bool fwd = before(sel_from, sel_to);
	*a = fwd ? sel_from : sel_to;
	*b = fwd ? sel_to : sel_from;
	return before(*a, *b);
}

static bool selected(long line, int col)
{
	struct place a, b, p = { line, col };
	return selection(&a, &b) && !before(p, a) && before(p, b);
}

/* ---------------------------------------------------------------- colors */

static uint32_t rgb(uint32_t c, uint32_t dflt)
{
	if (c & COLOR_RGB)
		return c & 0xffffff;
	if (c == COLOR_DEFAULT)
		return dflt;
	if (c < 16)
		return palette[c];
	if (c < 232) {                          /* a 6 x 6 x 6 cube */
		static const uint8_t level[6] = { 0, 95, 135, 175, 215, 255 };
		c -= 16;
		return (uint32_t)level[c / 36] << 16 | level[c / 6 % 6] << 8 | level[c % 6];
	}
	uint32_t grey = 8 + 10 * (c - 232);     /* and greys */
	return grey << 16 | grey << 8 | grey;
}

/* A cell's colors, as drawn (bold makes the first 8 bright, as xterm does). */
static void colors(const struct cell *c, uint32_t *fg, uint32_t *bg)
{
	uint32_t f = c->fg;
	if ((c->attr & ATTR_BOLD) && f < 8)
		f += 8;
	*fg = rgb(f, DEFAULT_FG);
	*bg = rgb(c->bg, DEFAULT_BG);
	if (c->attr & ATTR_REVERSE) {
		uint32_t t = *fg;
		*fg = *bg;
		*bg = t;
	}
}

/* --------------------------------------------------------------- drawing */

static void draw_row(struct draw *d, int y)
{
	const struct cell *row = screen_row(scr, y);
	int top = PAD + y * cell_h, cursor_y = scr->cy + scr->view;
	long line = screen_top(scr) + y;
	for (int x = 0; x < scr->cols; x++) {
		uint32_t fg, bg;
		colors(&row[x], &fg, &bg);
		if (selected(line, x)) {
			uint32_t t = fg;
			fg = bg;
			bg = t;
		}
		bool cursor = y == cursor_y && x == scr->cx && scr->cursor_on;
		if (cursor && focused) {        /* a block, the cell reversed */
			fg = bg;
			bg = CURSOR;
		}
		struct draw_rect r = { PAD + x * cell_w, top, cell_w, cell_h };
		draw_fill(d, r, draw_rgb(bg));
		if (cursor && !focused)
			draw_box(d, r, 1, draw_rgb(CURSOR));
		uint32_t ch = row[x].ch;
		if (ch && ch != ' ') {
			char u[4];
			size_t n = kbd_utf8(ch, u);
			draw_text_n(d, row[x].attr & ATTR_BOLD ? bold_font : font, r.x,
				    top + font->ascent, u, n, draw_rgb(fg));
		}
		if (row[x].attr & ATTR_UNDERLINE)
			draw_fill(d, (struct draw_rect){ r.x, top + font->ascent + 2, cell_w, 1 },
				  draw_rgb(fg));
	}
}

static void draw(struct gui_window *w, struct draw *d, void *arg)
{
	(void)arg;
	int width, height;
	gui_size(w, &width, &height);
	struct draw_rect c = d->clip;
	draw_fill(d, c, draw_rgb(DEFAULT_BG));
	int y0 = (c.y - PAD) / cell_h, y1 = (c.y + c.h - PAD + cell_h - 1) / cell_h;
	for (int y = y0 < 0 ? 0 : y0; y < y1 && y < scr->rows; y++)
		draw_row(d, y);
}

/* Have the rows that changed drawn again. */
static void damage(void)
{
	for (int y = 0; y < scr->rows; y++) {
		if (scr->dirty[y]) {
			gui_damage(window, (struct draw_rect){ 0, PAD + y * cell_h, PAD * 2 +
							       scr->cols * cell_w, cell_h });
			scr->dirty[y] = 0;
		}
	}
}

/* ------------------------------------------------------------- clipboard */

/* Draw again the rows lines a to b show (either way round). */
static void touch_lines(long a, long b)
{
	long top = screen_top(scr);
	for (long l = a < b ? a : b; l <= (a < b ? b : a); l++)
		if (l >= top && l < top + scr->rows)
			scr->dirty[l - top] = 1;
}

static void unselect(void)
{
	touch_lines(sel_from.line, sel_to.line);
	sel_from = sel_to;
	damage();
}

/* Ctrl-Shift-C: the text selected, a line end after each line but the last. */
static void copy(void)
{
	struct place a, b;
	if (!selection(&a, &b))
		return;
	size_t cap = (size_t)(b.line - a.line + 1) * (scr->cols * 4 + 1), len = 0;
	char *text = malloc(cap);
	if (!text)
		return;
	for (long l = a.line; l <= b.line; l++) {
		const struct cell *row = screen_line(scr, l);
		int from = l == a.line ? a.col : 0, to = l == b.line ? b.col : scr->cols;
		size_t end = len;                       /* (blanks at its end left out) */
		for (int x = from; row && x < to; x++) {
			uint32_t ch = row[x].ch ? row[x].ch : ' ';
			len += kbd_utf8(ch, text + len);
			if (ch != ' ')
				end = len;
		}
		len = end;
		if (l != b.line)
			text[len++] = '\n';
	}
	gui_copy(gui, text, len);
	free(text);
}

static void pasted(const char *text, size_t len, void *arg)
{
	(void)arg;
	if (!text)
		return;
	char *buf = malloc(len);                /* (a line end is Enter: CR) */
	if (!buf)
		return;
	for (size_t i = 0; i < len; i++)
		buf[i] = text[i] == '\n' ? '\r' : text[i];
	for (size_t i = 0; i < len;) {
		ssize_t n = write(master, buf + i, len - i < 4096 ? len - i : 4096);
		if (n <= 0)
			break;
		i += n;
	}
	free(buf);
	screen_scroll_view(scr, -scr->view);
	damage();
}

/* The place nearest the pointer. */
static struct place place_at(int x, int y)
{
	int col = (x - PAD + cell_w / 2) / cell_w, row = (y - PAD) / cell_h;
	col = col < 0 ? 0 : col > scr->cols ? scr->cols : col;
	row = y < PAD ? -1 : row >= scr->rows ? scr->rows : row;
	return (struct place){ screen_top(scr) + row, col };
}

/* ------------------------------------------------------------------ events */

static void resized(struct gui_window *w, int width, int height, void *arg)
{
	(void)w, (void)arg;
	int cols = (width - 2 * PAD) / cell_w, rows = (height - 2 * PAD) / cell_h;
	if (cols == scr->cols && rows == scr->rows)
		return;
	screen_resize(scr, cols, rows);
	sel_from = sel_to;                      /* (the lines are not what they were) */
	selecting = false;
	ioctl(master, TIOCSWINSZ, &(struct winsize){ .ws_col = scr->cols, .ws_row = scr->rows });
	gui_redraw(window);
}

static void focus(struct gui_window *w, bool on, void *arg)
{
	(void)w, (void)arg;
	focused = on;
	scr->dirty[scr->cy] = 1;
	damage();
}

static void key(struct gui_window *w, const struct gui_key *k, void *arg)
{
	(void)w, (void)arg;
	if (!k->value)
		return;
	bool shift = k->mods & KBD_SHIFT, ctrl_shift = shift && (k->mods & KBD_CTRL);
	if (ctrl_shift && k->code == KEY_A + ('c' - 'a')) {
		copy();
		return;
	}
	if ((ctrl_shift && k->code == KEY_A + ('v' - 'a')) || (shift && k->code == KEY_INSERT)) {
		gui_paste(gui, pasted, NULL);
		return;
	}
	if (shift && (k->code == KEY_PAGEUP || k->code == KEY_PAGEDOWN)) {
		screen_scroll_view(scr, (k->code == KEY_PAGEUP ? 1 : -1) * (scr->rows / 2));
		damage();
		return;
	}
	/* What it typed: a character, perhaps after a dead key's. */
	struct kbd_key kk = { .code = k->code, .repeat = k->value == 2, .mods = k->mods };
	const char *t = k->text, *end = t + strlen(t);
	if (t < end)
		kk.ch = utf8_next(&t, end);
	if (t < end) {
		kk.dead = kk.ch;
		kk.ch = utf8_next(&t, end);
	}
	char buf[KBD_TTY_MAX];
	size_t n = kbd_tty(&kk, buf);
	/* Cursor keys, in the mode full-screen programs ask for: ESC O A. */
	if (scr->app_cursor && n == 3 && buf[1] == '[' && strchr("ABCDHF", buf[2]))
		buf[1] = 'O';
	if (n) {
		write(master, buf, n);
		unselect();
		screen_scroll_view(scr, -scr->view);
		damage();
	}
}

static void pointer(struct gui_window *w, const struct gui_pointer *p, void *arg)
{
	(void)w, (void)arg;
	if (p->type == GUI_SCROLL) {
		screen_scroll_view(scr, p->scroll * 3);
		damage();
	} else if (p->type == GUI_ENTER) {
		gui_set_cursor(gui, DPY_CURSOR_TEXT);
	} else if (p->type == GUI_BUTTON && p->button == BTN_MIDDLE && p->down) {
		gui_paste(gui, pasted, NULL);
	} else if (p->type == GUI_BUTTON && p->button == BTN_LEFT) {
		if (p->down) {
			unselect();
			sel_from = sel_to = place_at(p->x, p->y);
		}
		selecting = p->down;
	} else if (p->type == GUI_MOTION && selecting) {
		struct place old = sel_to;
		sel_to = place_at(p->x, p->y);
		touch_lines(old.line, sel_to.line);
		touch_lines(sel_from.line, sel_to.line);
		damage();
	}
}

/* The program wrote. */
static void output(int fd, unsigned ev, void *arg)
{
	static char buf[65536];
	(void)ev, (void)arg;
	ssize_t n = read(fd, buf, sizeof(buf));
	if (n <= 0) {
		gui_quit(gui);                  /* (no one has the terminal now) */
		return;
	}
	screen_write(scr, buf, n);
	damage();
}

/* The screen answers (where the cursor is, and such). */
static void reply(const char *s, size_t len, void *arg)
{
	(void)arg;
	write(master, s, len);
}

static void title(const char *s, void *arg)
{
	(void)arg;
	gui_set_title(window, s);
}

static void exited(int fd, unsigned ev, void *arg)
{
	(void)fd, (void)ev, (void)arg;
	gui_quit(gui);
}

/* ---------------------------------------------------------------- the program */

/* Start argv on a new pty's slave, in the foreground; returns a descriptor for it. */
static int run(char *const argv[])
{
	int slave, pid = 0;
	struct winsize ws = { .ws_col = scr->cols, .ws_row = scr->rows };
	if (openpty(&master, &slave, NULL, NULL, &ws) < 0) {
		perror("term: a pty");
		return -1;
	}
	struct spawn_fd fds[3];
	for (int i = 0; i < 3; i++)
		fds[i] = (struct spawn_fd){ .fd = i, .handle = fd_handle(slave), .flags = O_RDWR };
	setenv("TERM", "xterm", 1);
	int proc = spawnvp(argv[0], argv, &(struct spawn_opts){ .flags = SPAWN_SETPGID,
							       .pid = &pid, .fds = fds,
							       .nfds = 3 });
	if (proc < 0) {
		fprintf(stderr, "term: %s: %s\n", argv[0], strerror(-proc));
		return -1;
	}
	tcsetpgrp(slave, pid);
	close(slave);                           /* (the program has it) */
	return proc_fd(proc);
}

static void usage(void)
{
	fprintf(stderr, "usage: term [-l] [-s size] [command [arg ...]]\n");
	exit(2);
}

int main(int argc, char **argv)
{
	static const struct gui_handlers handlers = {
		.draw = draw, .resized = resized, .key = key, .pointer = pointer, .focus = focus,
	};
	bool login = false;
	int size = 15, i = 1;
	for (; i < argc && argv[i][0] == '-'; i++) {
		if (strcmp(argv[i], "-l") == 0)
			login = true;
		else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc)
			size = atoi(argv[++i]);
		else
			usage();
	}
	if (size < 6 || size > 72 || (login && i < argc))
		usage();
	char *shell = getenv("SHELL");
	char *dflt[] = { login ? "/bin/login" : shell && *shell ? shell : "/bin/sh", NULL };
	char **cmd = i < argc ? argv + i : dflt;

	if (!(gui = gui_open())) {
		perror("term: the display");
		return 1;
	}
	font = font_named("mono", size);
	bold_font = font_named("mono-bold", size);
	cell_w = text_width(font, "M");
	cell_h = font->height;
	if (!(scr = screen_new(80, 24)))
		return 1;
	scr->reply = reply;
	scr->title = title;
	int proc = run(cmd);
	if (proc < 0)
		return 1;
	window = gui_window(gui, login ? "login" : "Terminal", 80 * cell_w + 2 * PAD,
			    24 * cell_h + 2 * PAD, &handlers, NULL);
	if (!window)
		return 1;
	gui_set_opaque(window, true);
	gui_set_min_size(window, 20 * cell_w + 2 * PAD, 4 * cell_h + 2 * PAD);
	gui_watch(gui, master, EPOLLIN, output, NULL);
	gui_watch(gui, proc, EPOLLIN, exited, NULL);
	return gui_run(gui) < 0;
}
