/*
 * The display server's parts: the clients and their protocol
 * (display.c), the windows and the pointer (wm.c), and the picture on
 * the screen (compose.c).
 */
#ifndef _DISPLAY_DISPLAY_H_
#define _DISPLAY_DISPLAY_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <inix/display.h>
#include <inix/input.h>
#include <inix/kbd.h>
#include <inix/server.h>
#include <inix/sys/queue.h>

#define MAX_CLIENTS     32
#define MAX_SURFACES    64      /* a client's */
#define MAX_BUFFERS     64      /* a client's */
#define EVENT_QUEUE     512     /* a client's events not yet read */
#define TITLE_MAX       64

struct rect {
	int x, y, w, h;
};

struct client;

/* Pixels a client draws into: part of a memory object, mapped read-only. */
struct buffer {
	struct client *c;
	uint32_t id;                    /* 0: a free slot */
	bool destroyed;                 /* by the client: kept while shown */
	void *map;                      /* the mapping (from a page boundary) */
	size_t map_size;
	const uint32_t *pixels;         /* in it */
	int width, height, stride;      /* stride in pixels */
	int format;                     /* DPY_XRGB8888, DPY_ARGB8888 */
	int refs;                       /* the client's (until destroyed), surfaces' */
};

/* What COMMIT applies (and a synchronised subsurface keeps till its parent's). */
struct surface_state {
	struct buffer *buf;
	bool attach;                    /* buf was set (perhaps to none) */
	struct rect damage;             /* in the buffer; w 0: none */
	bool frame;
};

struct surface {
	struct client *c;
	uint32_t id;                    /* 0: a free slot */
	int role;                       /* DPY_TOPLEVEL, ... */
	struct surface *parent;         /* a popup's, a subsurface's */
	struct rect r;                  /* its pixels on the screen */
	int sx, sy;                     /* popups, subsurfaces: r from the parent's corner */
	struct buffer *buf;             /* committed; NULL: none */
	bool mapped;                    /* on the screen (in the stack) */
	bool placed;                    /* has been put somewhere */
	bool frame_done;                /* send FRAME when the next frame is shown */

	struct surface_state pending;
	struct surface_state cached;    /* a synchronised subsurface's commit */
	bool has_cached;
	bool sync;                      /* subsurface: synchronised */
	bool move_pending;              /* subsurface: new sx, sy at the parent's commit */
	int next_sx, next_sy;

	/* Toplevels. */
	char title[TITLE_MAX];
	char app_id[TITLE_MAX];
	int min_w, min_h;
	struct rect geom;               /* the window proper (w 0: all of it) */
	bool decorated;                 /* the display draws its frame */
	unsigned state;                 /* DPY_STATE_* */
	struct rect saved;              /* where it was before maximized, ... */
	uint32_t serial;                /* of the last CONFIGURE sent */
	bool acked;                     /* ... which the client has answered */
	bool want;                      /* another to send when it has: */
	int want_w, want_h;
	bool place_on_ack;              /* move to place_x, place_y on the answer */
	int place_x, place_y;

	TAILQ_ENTRY(surface) stack;     /* on the screen, bottom to top */
};
TAILQ_HEAD(surface_list, surface);

struct client {
	bool used;
	int pid;                        /* gone when it is */
	struct buffer buffers[MAX_BUFFERS];
	struct surface surfaces[MAX_SURFACES];
	struct surface *cursor;         /* the pointer over our surfaces: this, */
	int cursor_shape;               /* else this shape */
	int hot_x, hot_y;
	struct dpy_event events[EVENT_QUEUE];
	unsigned ev_head, ev_count;
	uint64_t reader;                /* a FILE_READ waiting for events (token) */
	size_t reader_max;
	struct watchers watchers;
	int refs;                       /* processes holding the connection */
	bool overflow;                  /* read too little: to be ended */
	bool dead;                      /* ended: -EPROTO from now on */
};

/* display.c */
extern struct surface_list stack;   /* every surface on the screen, bottom to top */
extern struct kbd kbd;              /* the keyboard */
void send_event(struct client *c, const struct dpy_event *e);
void send_all(const struct dpy_event *e);   /* to every client */
bool frames_wanted(void);           /* does a client wait for a frame? */
void frames_shown(uint32_t ms);     /* one was shown: tell them */

/* wm.c: windows and the pointer */
extern struct surface *focus;       /* has the keyboard */
void wm_init(void);
void wm_update(struct surface *s);      /* on the screen or not, with what it has */
void wm_gone(struct surface *s);        /* about to be destroyed */
void wm_resized(struct surface *s, struct rect old);    /* old: where it was */
void wm_moved(struct surface *s);       /* a subsurface's sx, sy changed */
void wm_title(struct surface *s);
void wm_configure(struct surface *s, int w, int h);
void wm_acked(struct surface *s);
void wm_set_state(struct surface *s, unsigned state);
void wm_decorate(struct surface *s, bool on);
bool wm_interactive(struct surface *s, unsigned edges);  /* DPY_MOVE (0), DPY_RESIZE */
void wm_cursor_changed(struct client *c);
void wm_input(const struct input_event *e);
void wm_active(bool on);
struct rect wm_frame(const struct surface *s);  /* with its decorations */
struct rect wm_extent(const struct surface *s); /* and its shadow: all it draws on */
struct rect wm_opaque(const struct surface *s); /* what of the frame hides what is below */
void wm_draw_frame(const struct surface *s, uint32_t *dst, int stride, struct rect clip);
struct rect wm_cursor(void);
void wm_draw_cursor(uint32_t *dst, int stride, struct rect clip);

/* clip.c: the clipboard */
bool clip_offer(struct client *c, uint32_t id, const char *types, size_t len);
long clip_types(struct ipc_msg *reply);
long clip_receive(struct ipc_msg *req, const char *type, size_t len);
long clip_transfer(struct client *c, uint32_t id, struct ipc_msg *reply);
void clip_gone(struct client *c);       /* its offer and the pastes it owes go */

/* compose.c: the picture */
extern int screen_w, screen_h;
int compose_init(int fb_handle);
void damage(struct rect r);             /* to be drawn again, on the screen */
void damage_surface(const struct surface *s, struct rect r);    /* in its buffer */
uint64_t compose_tick(uint64_t now);    /* a frame if one is due */
void compose_active(bool on);
void compose_all(uint32_t *dst, bool pointer);  /* the whole picture, for a screenshot */
void blend(uint32_t *dst, int stride, const struct buffer *b, int x, int y, struct rect clip);

/* Rectangles. */
static inline struct rect rect_and(struct rect a, struct rect b)
{
	int x0 = a.x > b.x ? a.x : b.x, y0 = a.y > b.y ? a.y : b.y;
	int x1 = a.x + a.w < b.x + b.w ? a.x + a.w : b.x + b.w;
	int y1 = a.y + a.h < b.y + b.h ? a.y + a.h : b.y + b.h;
	return x1 > x0 && y1 > y0 ? (struct rect){ x0, y0, x1 - x0, y1 - y0 }
				  : (struct rect){ 0, 0, 0, 0 };
}

static inline struct rect rect_or(struct rect a, struct rect b)
{
	if (a.w <= 0 || a.h <= 0)
		return b;
	if (b.w <= 0 || b.h <= 0)
		return a;
	int x0 = a.x < b.x ? a.x : b.x, y0 = a.y < b.y ? a.y : b.y;
	int x1 = a.x + a.w > b.x + b.w ? a.x + a.w : b.x + b.w;
	int y1 = a.y + a.h > b.y + b.h ? a.y + a.h : b.y + b.h;
	return (struct rect){ x0, y0, x1 - x0, y1 - y0 };
}

static inline bool rect_in(struct rect r, int x, int y)
{
	return x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h;
}

static inline bool rect_covers(struct rect a, struct rect b)
{
	return b.x >= a.x && b.y >= a.y && b.x + b.w <= a.x + a.w && b.y + b.h <= a.y + a.h;
}

#endif
