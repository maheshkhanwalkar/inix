/*
 * libgui: windows on the display, for programs.
 *
 * A program opens the display (gui_open), makes windows with handlers
 * for what happens to them, and runs the loop (gui_run).  A window is
 * drawn by its draw handler, which libdraw does the drawing for: asked
 * for with gui_redraw (all of it) or gui_damage (a part), it is called
 * at the screen's pace, at most once a frame, with the part to draw as
 * the clip; the rest of the window is what was drawn before.  Sizes are
 * the display's to suggest (a user resizing, maximizing): the resized
 * handler says so, and everything is drawn again.
 *
 * Windows are framed by the display (title bar, buttons) unless they ask
 * to draw their own (gui_decorate).  Popups (menus) belong to a window,
 * at a place in it, and the display closes them when the user clicks
 * elsewhere (close handler).
 *
 * The loop also runs timers, and calls a function when a descriptor of
 * the program's is ready (gui_watch), so that a program waits in one
 * place for everything.  Nothing here is thread-safe: one thread uses a
 * connection.
 */
#ifndef _INIX_GUI_H_
#define _INIX_GUI_H_

#include <stdbool.h>
#include <stdint.h>
#include <inix/display.h>
#include <inix/draw.h>

struct gui;
struct gui_window;

struct gui_key {
	unsigned code;                  /* KEY_* (<inix/input.h>) */
	int value;                      /* 1 down, 2 repeated, 0 up */
	unsigned mods;                  /* KBD_* held (<inix/kbd.h>) */
	char text[9];                   /* what it typed, UTF-8 ("" if nothing) */
};

enum { GUI_ENTER, GUI_LEAVE, GUI_MOTION, GUI_BUTTON, GUI_SCROLL };

struct gui_pointer {
	int type;                       /* GUI_* */
	int x, y;                       /* in the window */
	unsigned button;                /* GUI_BUTTON: BTN_* */
	bool down;                      /* ... pressed or let go */
	int scroll;                     /* GUI_SCROLL: positive away from the user */
};

/* What happens to a window; any may be NULL. */
struct gui_handlers {
	void (*draw)(struct gui_window *w, struct draw *d, void *arg);
	void (*resized)(struct gui_window *w, int width, int height, void *arg);
	void (*key)(struct gui_window *w, const struct gui_key *k, void *arg);
	void (*pointer)(struct gui_window *w, const struct gui_pointer *p, void *arg);
	void (*focus)(struct gui_window *w, bool focused, void *arg);
	/* The user (or, for a popup, the display) closes it.  Without a handler
	   the window is destroyed, and the loop ends with the last window. */
	void (*close)(struct gui_window *w, void *arg);
};

/* The connection. */
struct gui *gui_open(void);             /* NULL (errno) if there is no display */
void gui_close(struct gui *g);
void gui_screen_size(struct gui *g, int *width, int *height);
int gui_run(struct gui *g);             /* until gui_quit: 0, or -1 if the display went */
void gui_quit(struct gui *g);
int gui_dispatch(struct gui *g, int timeout_ms);  /* one turn of the loop (-1: wait) */
void gui_set_cursor(struct gui *g, int shape);    /* DPY_CURSOR_*, over our windows */

/* Timers: fn(arg) after ms (and every ms if repeat); returns an id. */
int gui_timer(struct gui *g, int ms, bool repeat, void (*fn)(void *arg), void *arg);
void gui_timer_cancel(struct gui *g, int id);
/* fn(arg) as each second of the time of day starts (for clocks); an id as above. */
int gui_every_second(struct gui *g, void (*fn)(void *arg), void *arg);

/* fn(fd, events, arg) when fd is ready for events (EPOLLIN, ...); 0: no longer. */
int gui_watch(struct gui *g, int fd, unsigned events, void (*fn)(int fd, unsigned ev, void *arg),
	      void *arg);

/*
 * The clipboard.  gui_copy puts text on it: libgui keeps a copy, and the
 * loop writes it to whoever pastes, meanwhile.  gui_paste asks for what
 * is on it, as text, and calls done(text, len, arg) once all of it has
 * come, the loop running on meanwhile (text NULL: nothing to paste, or
 * nothing as text).  The text, NUL-ended, is done's only until it returns.
 */
#define GUI_PASTE_MAX   (16 << 20)      /* more is cut off */
void gui_copy(struct gui *g, const char *text, size_t len);
int gui_paste(struct gui *g, void (*done)(const char *text, size_t len, void *arg), void *arg);

/* Windows. */
struct gui_window *gui_window(struct gui *g, const char *title, int width, int height,
			      const struct gui_handlers *h, void *arg);
struct gui_window *gui_popup(struct gui_window *parent, int x, int y, int width, int height,
			     const struct gui_handlers *h, void *arg);
/* A panel: a bar as wide as the screen, height high, along its top or bottom. */
struct gui_window *gui_panel(struct gui *g, bool bottom, int height,
			     const struct gui_handlers *h, void *arg);
void gui_window_destroy(struct gui_window *w);
void gui_redraw(struct gui_window *w);
void gui_damage(struct gui_window *w, struct draw_rect r);
void gui_size(struct gui_window *w, int *width, int *height);
void gui_set_title(struct gui_window *w, const char *title);
void gui_set_min_size(struct gui_window *w, int width, int height);
void gui_set_maximized(struct gui_window *w, bool on);
void gui_set_fullscreen(struct gui_window *w, bool on);
unsigned gui_state(struct gui_window *w);       /* DPY_CF_* from the last CONFIGURE */
void gui_decorate(struct gui_window *w, bool by_display);
/*
 * The window draws every pixel, opaque: its buffers have no alpha, which
 * the display copies rather than blends, and does not draw what is
 * below.  (A new buffer is made at the next frame; all is drawn again.)
 */
void gui_set_opaque(struct gui_window *w, bool opaque);
void gui_move(struct gui_window *w);            /* in a button press: the user moves it */
void gui_resize(struct gui_window *w, unsigned edges);
struct gui *gui_of(struct gui_window *w);

#endif
