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
#include <sys/queue.h>
#include <inix/display.h>
#include <inix/input.h>
#include <inix/kbd.h>
#include <inix/server.h>

#define MAX_CLIENTS     32
#define MAX_SURFACES    32      /* a client's */
#define MAX_BUFFERS     64      /* a client's */
#define EVENT_QUEUE     512     /* a client's events not yet read */
#define TITLE_MAX       64

struct rect {
	int x, y, w, h;
};

struct client;

/* Pixels a client draws into: a memory object, mapped read-only. */
struct buffer {
	struct client *c;
	uint32_t id;                    /* 0: a free slot */
	bool destroyed;                 /* by the client: kept while shown */
	const uint32_t *pixels;
	size_t map_size;
	int width, height, stride;      /* stride in pixels */
	int format;                     /* DPY_XRGB8888, DPY_ARGB8888 */
	int refs;                       /* the client's (until destroyed), surfaces' */
};

struct surface {
	struct client *c;
	uint32_t id;                    /* 0: a free slot */
	int role;                       /* DPY_TOPLEVEL, DPY_POPUP */
	struct surface *parent;         /* a popup's */
	struct rect r;                  /* its pixels on the screen */
	struct buffer *buf;             /* shown (committed); NULL: not on the screen */
	char title[TITLE_MAX];
	int min_w, min_h;
	bool frame_done;                /* send FRAME when the next frame is shown */
	uint32_t serial;                /* of the last CONFIGURE sent */
	bool acked;                     /* ... which the client has answered */
	bool want;                      /* a size to suggest once it has: */
	int want_w, want_h;
	bool placed;                    /* has been put somewhere on the screen */

	/* What COMMIT applies. */
	struct {
		struct buffer *buf;
		bool attach;            /* buf was set (perhaps to none) */
		struct rect damage;     /* in the buffer; w 0: none */
		bool frame;
	} pending;

	TAILQ_ENTRY(surface) stack;     /* on the screen, bottom to top */
};
TAILQ_HEAD(surface_list, surface);

struct client {
	bool used;
	int pid;                        /* gone when it is */
	struct buffer buffers[MAX_BUFFERS];
	struct surface surfaces[MAX_SURFACES];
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
bool frames_wanted(void);           /* does a client wait for a frame? */
void frames_shown(uint32_t ms);     /* one was shown: tell them */

/* wm.c: windows and the pointer */
extern struct surface *focus;       /* has the keyboard */
void wm_init(void);
void wm_map(struct surface *s);         /* it is on the screen now */
void wm_unmap(struct surface *s);       /* it is not */
void wm_resized(struct surface *s, struct rect old);    /* old: where it was */
void wm_title(struct surface *s);
void wm_configure(struct surface *s, int w, int h);
void wm_acked(struct surface *s);
void wm_input(const struct input_event *e);
void wm_active(bool on);
struct rect wm_frame(const struct surface *s);  /* with its decorations */
void wm_draw_frame(const struct surface *s, uint32_t *dst, int stride, struct rect clip);
struct rect wm_cursor(void);
void wm_draw_cursor(uint32_t *dst, int stride, struct rect clip);

/* compose.c: the picture */
extern int screen_w, screen_h;
int compose_init(int fb_handle);
void damage(struct rect r);             /* to be drawn again, on the screen */
void damage_surface(const struct surface *s, struct rect r);    /* in its buffer */
uint64_t compose_tick(uint64_t now);    /* a frame if one is due */
void compose_active(bool on);
void compose_all(uint32_t *dst);        /* the whole picture, for a screenshot */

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
