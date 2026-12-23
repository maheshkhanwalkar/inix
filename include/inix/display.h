/*
 * The display protocol (servers/display): windows on the screen.
 *
 * A client opens a connection (DPY_OPEN on the service handle "display"),
 * a badged handle that is also a file: read() on it returns events, and
 * epoll can wait for them.  Pixels go through shared memory: the client
 * draws into memory objects (<sys/memobj.h>) it has made buffers of
 * (DPY_BUFFER), which the display maps read-only.  Everything else goes
 * in batches of commands (DPY_BATCH), typically one per frame.
 *
 * A surface is a rectangle of pixels with a role: a toplevel window
 * (the display puts it in a frame, with a title bar, and the user moves,
 * resizes and closes it) or a popup (a menu, placed relative to its
 * parent, closed by a click outside it).  A surface's buffer, the part
 * of it that changed and a FRAME request are pending until COMMIT,
 * which applies them all at once, so a frame is never seen half drawn;
 * its title and smallest size apply at once.  Its size is its buffer's.
 *
 * Buffers: once committed, a buffer is the display's to read until it
 * sends RELEASE (another was committed in its place); clients draw into
 * another meanwhile.  Frames: FRAME asks for an event when the display
 * has shown the next commit, the time to draw the one after it, so that
 * an animation goes at the screen's pace.  Sizes: the display suggests
 * one with CONFIGURE (0 x 0: the client chooses), and the client answers
 * with ACK_CONFIGURE and a commit of that size.
 *
 * Ids of surfaces and buffers are the client's choice (not 0), so that
 * nothing waits for an answer.  A command of a batch that is wrong (an
 * id not there) ends the connection: -EPROTO from then on.  DPY_BUFFER
 * is answered (-EINVAL: a buffer the memory object is too small for).
 */
#ifndef _INIX_DISPLAY_H_
#define _INIX_DISPLAY_H_

#include <stdint.h>

/* On the service handle. */
#define DPY_OPEN        0x0c00  /* -> w3: a connection */
#define DPY_SCREENSHOT  0x0c01  /* root: w3: memory object of width * height * 4 bytes,
				   filled with the screen as XRGB8888 -> w1: width,
				   w2: height */
/* On a connection (besides FILE_READ, FILE_POLL, FILE_CLOSE). */
#define DPY_BUFFER      0x0c02  /* w0: id, w1: width | height << 32, w2: stride (bytes)
				   | format << 32, w3: memory object */
#define DPY_BATCH       0x0c03  /* bulk: commands */
#define DPY_INFO        0x0c04  /* -> w1: the screen's width, w2: height */

/* Pixel formats: 32 bits, 0xAARRGGBB in memory order of a uint32_t. */
#define DPY_XRGB8888    0       /* opaque */
#define DPY_ARGB8888    1       /* alpha, premultiplied */

/* Surface roles. */
#define DPY_TOPLEVEL    1
#define DPY_POPUP       2

/*
 * Commands: a header and its arguments, as 32-bit words; size is the
 * whole command's, in bytes (a multiple of 4).
 */
struct dpy_cmd {
	uint16_t op;
	uint16_t size;
	uint32_t id;            /* the surface (or buffer) it is about */
};

enum {
	DPY_SURFACE = 1,        /* role, parent (popups: else 0), x, y (popups: from the
				   parent's top left) */
	DPY_ATTACH,             /* buffer (0: none, which hides the surface) */
	DPY_DAMAGE,             /* x, y, w, h: changed, in the buffer */
	DPY_TITLE,              /* the title, in UTF-8 (to the command's end) */
	DPY_MIN_SIZE,           /* w, h: the smallest size it can be */
	DPY_FRAME,              /* an event when the next commit is shown */
	DPY_ACK_CONFIGURE,      /* serial */
	DPY_COMMIT,             /* apply what is pending */
	DPY_DESTROY,            /* the surface goes */
	DPY_DESTROY_BUFFER,     /* the buffer goes (id: the buffer's) */
};

/* Events, 32 bytes each. */
struct dpy_event {
	uint16_t type;
	uint16_t flags;
	uint32_t id;            /* the surface (RELEASE: the buffer) */
	int32_t x, y;           /* pointer events: where, in the surface */
	uint32_t a, b;          /* by type */
	char text[8];           /* KEY: what it typed, UTF-8, NUL padded */
};

enum {
	DPY_EV_CONFIGURE = 1,   /* a: width, b: height (0: yours), flags: DPY_CF_*, x: serial */
	DPY_EV_CLOSE,           /* the user asks the window to close (or the popup is done) */
	DPY_EV_FOCUS,           /* a: 1 the keyboard is the surface's now, 0 no longer */
	DPY_EV_FRAME,           /* a: the time it was shown, in ms */
	DPY_EV_RELEASE,         /* the buffer is the client's again */
	DPY_EV_ENTER,           /* the pointer came into the surface, at x, y */
	DPY_EV_LEAVE,           /* it went */
	DPY_EV_MOTION,          /* it moved to x, y */
	DPY_EV_BUTTON,          /* a: BTN_*, b: 1 down, 0 up, at x, y */
	DPY_EV_SCROLL,          /* a: the wheel's turn (positive: away from the user) */
	DPY_EV_KEY,             /* a: KEY_*, b: 1 down, 2 repeated, 0 up, flags: KBD_* held,
				   text: what it typed */
};

#define DPY_CF_FOCUSED  0x1
#define DPY_CF_RESIZING 0x2

#endif
