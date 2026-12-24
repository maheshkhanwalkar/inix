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
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <inix/gui.h>
#include <inix/input.h>
#include <inix/kbd.h>
#include <inix/server.h>
#include <inix/spawn.h>
#include <inix/tty.h>
#include <sys/spawn.h>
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
	for (int x = 0; x < scr->cols; x++) {
		uint32_t fg, bg;
		colors(&row[x], &fg, &bg);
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

/* ------------------------------------------------------------------ events */

static void resized(struct gui_window *w, int width, int height, void *arg)
{
	(void)w, (void)arg;
	int cols = (width - 2 * PAD) / cell_w, rows = (height - 2 * PAD) / cell_h;
	if (cols == scr->cols && rows == scr->rows)
		return;
	screen_resize(scr, cols, rows);
	tty_setsize(master, scr->cols, scr->rows);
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
	if ((k->mods & KBD_SHIFT) && (k->code == KEY_PAGEUP || k->code == KEY_PAGEDOWN)) {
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
	if (pty_open(&master, &slave) < 0) {
		perror("term: a pty");
		return -1;
	}
	tty_setsize(master, scr->cols, scr->rows);
	struct spawn_fd fds[3];
	for (int i = 0; i < 3; i++)
		fds[i] = (struct spawn_fd){ i, fd_handle(slave), O_RDWR, 0 };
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
