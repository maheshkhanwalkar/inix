/*
 * The display protocol (servers/display): windows on the screen.
 *
 * A client opens a connection (DPY_OPEN on the service handle "display"),
 * a badged handle that is also a file: read() on it returns events, and
 * epoll can wait for them.  Pixels go through shared memory: the client
 * draws into memory objects (<sys/memobj.h>, or a memfd: <sys/mman.h>)
 * and makes buffers of parts of them (DPY_BUFFER), which the display maps
 * read-only.  Everything else goes in batches of commands (DPY_BATCH),
 * typically one per frame.
 *
 * The protocol follows Wayland's model closely, so that Wayland clients
 * can be served through a bridge that translates one for one:
 * wl_surface, wl_subsurface, xdg_toplevel and xdg_popup are surfaces of
 * these roles; wl_shm_pool buffers are DPY_BUFFERs at offsets of one
 * memory object; xdg-decoration is DPY_DECORATION; cursor-shape is
 * DPY_SET_CURSOR.
 *
 * A surface is a rectangle of pixels with a role:
 *
 * - a toplevel: a window.  Unless it draws its own decorations, the
 *   display puts it in a frame (title bar, buttons, border) by which the
 *   user moves, resizes, maximizes and closes it.  One that draws its own
 *   asks the display to move or resize it while a button is held
 *   (DPY_MOVE, DPY_RESIZE), and to maximize it (DPY_SET_STATE).
 * - a popup: a menu, say, placed from its parent's top left, above
 *   everything; a click elsewhere closes it (CLOSE).
 * - a subsurface: part of its parent, drawn above it at an offset
 *   (DPY_SUB_POSITION) and moving with it; a video in a window, say.  It
 *   is shown while its parent is.  A synchronised one (the default)
 *   keeps its commits until its parent's next commit, so that the two
 *   change in the same frame.
 * - a cursor: the pointer's picture, while it is over the client's
 *   surfaces (DPY_SET_CURSOR); never shown otherwise.
 *
 * A surface's buffer, the part of it that changed and a FRAME request
 * are pending until COMMIT, which applies them all at once, so a frame
 * is never seen half drawn; everything else applies at once.  Its size is
 * its buffer's.  Its geometry (DPY_GEOMETRY) is the part that is the
 * window proper, without shadows: sizes the display suggests, and its
 * placing, are of that.
 *
 * Buffers: once committed, a buffer is the display's to read until it
 * sends RELEASE (another was committed in its place); clients draw into
 * another meanwhile.  Frames: FRAME asks for an event when the display
 * has shown the next commit, the time to draw the one after it, so that
 * an animation goes at the screen's pace.  Sizes: the display suggests
 * one with CONFIGURE (0 x 0: the client chooses), with the window's
 * state, and the client answers with ACK_CONFIGURE and a commit of that
 * size.
 *
 * The clipboard is Wayland's selection: what is copied stays with the
 * client that copied it, which offers it in some types (MIME types:
 * "text/plain;charset=utf-8") with DPY_SET_SELECTION.  A client that
 * pastes makes a pipe and sends its write end, with the type it wants,
 * by DPY_RECEIVE; the owner is told (SEND), fetches the pipe with
 * DPY_TRANSFER, writes the data and closes it, and the paster reads to
 * the end.  Nothing waits on another client, and the data can be any
 * size.  (The write end is a served file: the paster sends it FILE_DUP
 * first, for the owner's close, as spawn does.)  Every client hears
 * when the clipboard changes (SELECTION); the owner, when it is no
 * longer the owner (CANCELLED).  A client that ends takes its offer.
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
#define DPY_SCREENSHOT  0x0c01  /* root: w0: DPY_SHOT_*, w3: memory object of width *
				   height * 4 bytes, filled with the screen as XRGB8888
				   -> w1: width, w2: height */
#define DPY_SHOT_POINTER 0x1    /* with the pointer */
/* On a connection (besides FILE_READ, FILE_POLL, FILE_CLOSE). */
#define DPY_BUFFER      0x0c02  /* w0: id | offset << 32, w1: width | height << 32,
				   w2: stride (bytes) | format << 32, w3: memory object */
#define DPY_BATCH       0x0c03  /* bulk: commands */
#define DPY_INFO        0x0c04  /* -> w1: the screen's width, w2: height */
#define DPY_SELECTION_TYPES 0x0c05 /* -> bulk: the clipboard's types, each ended by a NUL
				      (-ENOENT: it is empty) */
#define DPY_RECEIVE     0x0c06  /* bulk: one of them; w3: a pipe's write end, for the owner
				   to write it to (-ENOENT: empty, -EINVAL: no such type) */
#define DPY_TRANSFER    0x0c07  /* w0: a SEND event's b -> w3: that pipe's write end,
				   bulk: the type wanted */

/* Pixel formats: 32 bits, 0xAARRGGBB as a uint32_t (wl_shm's two). */
#define DPY_ARGB8888    0       /* alpha, premultiplied */
#define DPY_XRGB8888    1       /* opaque */

/* Surface roles. */
#define DPY_TOPLEVEL    1
#define DPY_POPUP       2
#define DPY_SUBSURFACE  3
#define DPY_CURSOR      4
#define DPY_PANEL       5       /* a bar along the top (x 0) or bottom (x 1) of the
				   screen, as wide, above windows; maximized ones
				   leave it room (layer-shell's exclusive zone) */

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
	DPY_SURFACE = 1,        /* role, parent (popups, subsurfaces: else 0), x, y (from
				   the parent's top left) */
	DPY_ATTACH,             /* buffer (0: none, which hides the surface) */
	DPY_DAMAGE,             /* x, y, w, h: changed, in the buffer */
	DPY_TITLE,              /* the title, in UTF-8 (to the command's end) */
	DPY_MIN_SIZE,           /* w, h: the smallest size it can be */
	DPY_FRAME,              /* an event when the next commit is shown */
	DPY_ACK_CONFIGURE,      /* serial */
	DPY_COMMIT,             /* apply what is pending */
	DPY_DESTROY,            /* the surface goes */
	DPY_DESTROY_BUFFER,     /* the buffer goes (id: the buffer's) */
	DPY_APP_ID,             /* what program it is, for the user (to the end) */
	DPY_GEOMETRY,           /* x, y, w, h: the window proper (0 x 0: all of it) */
	DPY_DECORATION,         /* DPY_DECO_*: who draws the frame */
	DPY_SET_STATE,          /* DPY_STATE_* wanted (a CONFIGURE answers) */
	DPY_MOVE,               /* the user moves the window, while the button is held */
	DPY_RESIZE,             /* edges (DPY_EDGE_*): resizes it, the same way */
	DPY_SUB_POSITION,       /* x, y: from the parent (at its next commit) */
	DPY_SUB_SYNC,           /* 1: commits wait for the parent's (the default), 0: not */
	DPY_SET_CURSOR,         /* shape (DPY_CURSOR_*), hot x, y: the pointer's picture over
				   our surfaces; id: a cursor surface, 0: the shape */
	DPY_SET_SELECTION,      /* id: the client's name for its offer (0: none, which gives
				   up ours); the types it is in, each ended by a NUL, to the end */
};

#define DPY_DECO_CLIENT 0       /* the client draws its own */
#define DPY_DECO_SERVER 1       /* the display frames it (the default) */

#define DPY_STATE_MAXIMIZED  0x1
#define DPY_STATE_FULLSCREEN 0x2

#define DPY_EDGE_LEFT   0x1
#define DPY_EDGE_RIGHT  0x2
#define DPY_EDGE_TOP    0x4
#define DPY_EDGE_BOTTOM 0x8

/* The display's own pointer pictures. */
enum {
	DPY_CURSOR_ARROW,
	DPY_CURSOR_TEXT,
	DPY_CURSOR_HAND,
	DPY_CURSOR_MOVE,
	DPY_CURSOR_EW,          /* resize: left and right */
	DPY_CURSOR_NS,
	DPY_CURSOR_NWSE,
	DPY_CURSOR_NESW,
	DPY_CURSOR_NONE,        /* hidden */
	DPY_CURSOR_SHAPES
};

/* Events, 32 bytes each. */
struct dpy_event {
	uint16_t type;
	uint16_t flags;
	uint32_t id;            /* the surface (RELEASE: the buffer; SEND, CANCELLED: the offer) */
	int32_t x, y;           /* pointer events: where, in the surface */
	uint32_t a, b;          /* by type */
	char text[8];           /* KEY: what it typed, UTF-8, NUL padded if shorter */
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
	DPY_EV_SEND,            /* id: our offer; a client pastes it: b names the transfer */
	DPY_EV_CANCELLED,       /* id: our offer, which is no longer the clipboard */
	DPY_EV_SELECTION,       /* the clipboard changed; a: 1 it has something, 0 not */
};

/* CONFIGURE flags: the window's state. */
#define DPY_CF_FOCUSED    0x1
#define DPY_CF_RESIZING   0x2
#define DPY_CF_MAXIMIZED  0x4
#define DPY_CF_FULLSCREEN 0x8
#define DPY_CF_DECORATED  0x10  /* the display draws its frame */

#endif
