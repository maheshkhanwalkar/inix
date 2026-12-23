/*
 * Windows and the pointer.
 *
 * A window is a toplevel surface with the popups and subsurfaces that
 * hang from it; they move, rise and go with it.  The display frames a
 * toplevel (a title bar with the title, a maximize and a close button,
 * and a border) unless the client draws its own decorations.  Dragging
 * the title bar moves the window; dragging the border resizes it: the
 * display suggests sizes (CONFIGURE), the client draws them, and the
 * window follows what it commits, so it is never seen at a size it has
 * not drawn.  A client that draws its own asks for the same drags
 * (DPY_MOVE, DPY_RESIZE) while a button is held.  Maximizing and full
 * screen suggest the screen's size, and the window is put in place
 * when the client answers.
 *
 * A frame has rounded top corners, and toplevels and popups cast a
 * soft shadow, drawn round them (wm_extent) before what is below is
 * covered; only the frame's straight part hides what is below.
 *
 * A panel (DPY_PANEL) is a bar along the top or the bottom of the
 * screen, above windows, as layer-shell's are: maximized windows leave
 * it room (the work area), and new ones are put below it.  It does not
 * take the keyboard when clicked.
 *
 * A click raises a window and gives it the keyboard; so does being new.
 * Double-clicking the title bar maximizes; Alt-drag moves a window from
 * anywhere in it, and Alt-Tab raises the one at the bottom.  A popup is
 * placed from its parent's corner, kept on the screen, and has the
 * keyboard while it is up; a click outside it closes it (its client is
 * sent CLOSE, and destroys it).
 *
 * The pointer goes to the surface under it, in that surface's own
 * coordinates.  While a button is held it stays with the surface the
 * press was in (an implicit grab), so that a drag ends where it began;
 * but a popup that the press opens takes it, and the release goes to
 * the popup, so that a menu can be pressed open, dragged and let go.
 * The display draws the pointer itself, above everything: one of its own
 * shapes, or a client's cursor surface while the pointer is over that
 * client's surfaces.
 */
#include <math.h>
#include <string.h>
#include <inix/draw.h>
#include <inix/sys.h>
#include "display.h"

#define TITLE_H         32      /* the title bar, above a window */
#define BORDER          4       /* round the rest of it */
#define BUTTON_W        24      /* each button, at the right of the title bar */
#define RADIUS          9       /* the frame's top corners */
#define SHADOW          18      /* how far a shadow reaches */
#define SHADOW_DY       4       /* and how far down it is */
#define MIN_SIZE        32      /* the smallest a window is resized to */
#define DOUBLE_CLICK_NS 400000000ull

/* The frame: a title bar shading from top to bottom (= the border). */
#define TITLE_TOP       0x4a5468
#define FRAME_FOCUSED   0x3a4252
#define TITLE_TOP_OTHER 0x353b48
#define FRAME_OTHER     0x2f3440
#define TITLE_TEXT      0xeceff4
#define TITLE_TEXT_OTHER 0x8a93a5
#define CLOSE_COLOR     0xd06a74
#define MAXIMIZE_COLOR  0x8fbf7a
#define BUTTON_OTHER    0x4c566a
#define SHADOW_COLOR    0x78000000      /* (alpha at its edge) */

/* Where in a surface (hit()). */
enum { NOWHERE, CONTENT, TITLE, CLOSE, MAXIMIZE, EDGE };

struct surface *focus;
static int px, py;                      /* the pointer */
static int dx, dy;                      /* motion not yet acted on (until EV_SYN) */
static unsigned buttons;                /* held: 1 << (BTN_* - BTN_LEFT) */
static struct surface *pointer_in;      /* has the pointer (ENTER sent) */
static struct surface *grab;            /* has it while buttons are held */
static int next_x = 48, next_y = 48;    /* where the next window goes */
static struct surface *last_click;      /* for double clicks on a title bar */
static uint64_t last_click_time;

static struct {
	enum { NO_DRAG, MOVE, RESIZE } kind;
	struct surface *s;
	unsigned edges;                 /* RESIZE: which ones are dragged (DPY_EDGE_*) */
	int px, py;                     /* the pointer when it began */
	struct rect r;                  /* the surface then */
	int w, h;                       /* its geometry's size */
} drag;

/* The pointer's picture now: a shape, or a client's cursor surface. */
static struct {
	int shape;
	struct surface *s;
	int hot_x, hot_y;
	struct rect r;                  /* where it was drawn */
} cursor;

static void pointer_moved(void);

/* ------------------------------------------------------------ surfaces */

static struct surface *root(struct surface *s)
{
	while (s && s->parent)
		s = s->parent;
	return s;
}

static bool descends(const struct surface *s, const struct surface *from)
{
	for (s = s ? s->parent : NULL; s; s = s->parent)
		if (s == from)
			return true;
	return false;
}

static bool framed(const struct surface *s)
{
	return s->role == DPY_TOPLEVEL && s->decorated && !(s->state & DPY_STATE_FULLSCREEN);
}

static struct rect frame_of(const struct surface *s, struct rect r)
{
	if (!framed(s))
		return r;
	return (struct rect){ r.x - BORDER, r.y - TITLE_H, r.w + 2 * BORDER,
			      r.h + TITLE_H + BORDER };
}

struct rect wm_frame(const struct surface *s)
{
	return frame_of(s, s->r);
}

static bool shadowed(const struct surface *s)
{
	return framed(s) || s->role == DPY_POPUP || s->role == DPY_PANEL;
}

/* A frame at r and its shadow: all a surface draws on. */
static struct rect extent_of(const struct surface *s, struct rect r)
{
	struct rect f = frame_of(s, r);
	if (!shadowed(s))
		return f;
	return (struct rect){ f.x - SHADOW, f.y - SHADOW + SHADOW_DY, f.w + 2 * SHADOW,
			      f.h + 2 * SHADOW };
}

struct rect wm_extent(const struct surface *s)
{
	return extent_of(s, s->r);
}

/* What hides all that is below it: the frame less its rounded corners. */
struct rect wm_opaque(const struct surface *s)
{
	struct rect f = wm_frame(s);
	if (framed(s))
		f = (struct rect){ f.x, f.y + RADIUS, f.w, f.h - RADIUS };
	return f;
}

/* The screen less the panels. */
static struct rect work_area(void)
{
	struct rect w = { 0, 0, screen_w, screen_h };
	struct surface *s;
	TAILQ_FOREACH(s, &stack, stack) {
		if (s->role != DPY_PANEL)
			continue;
		if (s->sx)              /* (the bottom) */
			w.h = s->r.y - w.y < w.h ? s->r.y - w.y : w.h;
		else if (s->r.h > w.y) {
			w.h -= s->r.h - w.y;
			w.y = s->r.h;
		}
	}
	return w;
}

/* The window proper, in the surface (DPY_GEOMETRY). */
static struct rect geometry(const struct surface *s)
{
	return s->geom.w > 0 && s->geom.h > 0 ? s->geom : (struct rect){ 0, 0, s->r.w, s->r.h };
}

static bool visible(const struct surface *s)
{
	if (!s->buf || s->role == DPY_CURSOR)
		return false;
	return s->role == DPY_TOPLEVEL || s->role == DPY_PANEL ||
	       (s->parent && visible(s->parent));
}

static void event(struct surface *s, uint16_t type, uint32_t a, uint32_t b)
{
	struct dpy_event e = { .type = type, .id = s->id, .a = a, .b = b,
			       .x = px - s->r.x, .y = py - s->r.y };
	send_event(s->c, &e);
}

#define FOREACH_CHILD(p, s)                                                  \
	for (struct surface *p = (s)->c->surfaces;                           \
	     p < (s)->c->surfaces + MAX_SURFACES; p++)                       \
		if (p->id && p->parent == (s))

/* ---------------------------------------------------------- the pointer */

static const struct shape {
	int w, h, hot_x, hot_y;
	bool outline;                   /* white round the black */
	const char *rows[17];
} shapes[DPY_CURSOR_SHAPES] = {
	[DPY_CURSOR_ARROW] = { 11, 17, 0, 0, false, {
		"X          ", "XX         ", "X.X        ", "X..X       ", "X...X      ",
		"X....X     ", "X.....X    ", "X......X   ", "X.......X  ", "X........X ",
		"X.....XXXXX", "X..X..X    ", "X.X X..X   ", "XX  X..X   ", "X    X..X  ",
		"     X..X  ", "      XX   " } },
	[DPY_CURSOR_TEXT] = { 7, 16, 3, 8, true, {
		"XXX XXX", "   X   ", "   X   ", "   X   ", "   X   ", "   X   ", "   X   ",
		"   X   ", "   X   ", "   X   ", "   X   ", "   X   ", "   X   ", "   X   ",
		"   X   ", "XXX XXX" } },
	[DPY_CURSOR_HAND] = { 12, 15, 5, 0, false, {
		"    XX      ", "   X..X     ", "   X..X     ", "   X..X     ", "   X..XXX   ",
		"   X..X..XX ", "XX X..X..X.X", "X.XX.......X", "X..X.......X", " X.........X",
		"  X........X", "  X.......X ", "   X......X ", "   X.....X  ", "    XXXXXX  " } },
	[DPY_CURSOR_MOVE] = { 13, 13, 6, 6, true, {
		"      X      ", "     XXX     ", "    XXXXX    ", "      X      ",
		"  X   X   X  ", " XX   X   XX ", "XXXXXXXXXXXXX", " XX   X   XX ",
		"  X   X   X  ", "      X      ", "    XXXXX    ", "     XXX     ",
		"      X      " } },
	[DPY_CURSOR_EW] = { 13, 5, 6, 2, true, {
		"  X       X  ", " XX       XX ", "XXXXXXXXXXXXX", " XX       XX ",
		"  X       X  " } },
	[DPY_CURSOR_NS] = { 5, 13, 2, 6, true, {
		"  X  ", " XXX ", "XXXXX", "  X  ", "  X  ", "  X  ", "  X  ", "  X  ",
		"  X  ", "  X  ", "XXXXX", " XXX ", "  X  " } },
	[DPY_CURSOR_NWSE] = { 11, 11, 5, 5, true, {
		"XXXXX      ", "XXXX       ", "XXX        ", "XX X       ", "X   X      ",
		"     X     ", "      X   X", "       X XX", "        XXX", "       XXXX",
		"      XXXXX" } },
	[DPY_CURSOR_NESW] = { 11, 11, 5, 5, true, {
		"      XXXXX", "       XXXX", "        XXX", "       X XX", "      X   X",
		"     X     ", "X   X      ", "XX X       ", "XXX        ", "XXXX       ",
		"XXXXX      " } },
	[DPY_CURSOR_NONE] = { 0, 0, 0, 0, false, { 0 } },
};

static int edge_shape(unsigned edges)
{
	switch (edges) {
	case DPY_EDGE_LEFT: case DPY_EDGE_RIGHT:
		return DPY_CURSOR_EW;
	case DPY_EDGE_TOP: case DPY_EDGE_BOTTOM:
		return DPY_CURSOR_NS;
	case DPY_EDGE_LEFT | DPY_EDGE_TOP: case DPY_EDGE_RIGHT | DPY_EDGE_BOTTOM:
		return DPY_CURSOR_NWSE;
	}
	return DPY_CURSOR_NESW;
}

struct rect wm_cursor(void)
{
	if (cursor.s)
		return cursor.s->buf ? (struct rect){ px - cursor.hot_x, py - cursor.hot_y,
						      cursor.s->buf->width, cursor.s->buf->height }
				     : (struct rect){ 0, 0, 0, 0 };
	const struct shape *sh = &shapes[cursor.shape];
	return (struct rect){ px - sh->hot_x - 1, py - sh->hot_y - 1, sh->w + 2, sh->h + 2 };
}

/* The shape's pixel at x, y (from its top left): 0 none, 1 black, 2 white. */
static int shape_at(const struct shape *sh, int x, int y)
{
	if (x >= 0 && y >= 0 && x < sh->w && y < sh->h && sh->rows[y][x] != ' ')
		return sh->rows[y][x] == 'X' ? 1 : 2;
	if (!sh->outline)
		return 0;
	for (int j = -1; j <= 1; j++)
		for (int i = -1; i <= 1; i++)
			if (x + i >= 0 && y + j >= 0 && x + i < sh->w && y + j < sh->h &&
			    sh->rows[y + j][x + i] == 'X')
				return 2;
	return 0;
}

void wm_draw_cursor(uint32_t *dst, int stride, struct rect clip)
{
	struct rect r = rect_and(wm_cursor(), clip);
	if (cursor.s) {
		if (cursor.s->buf)
			blend(dst, stride, cursor.s->buf, px - cursor.hot_x, py - cursor.hot_y, r);
		return;
	}
	const struct shape *sh = &shapes[cursor.shape];
	for (int y = r.y; y < r.y + r.h; y++)
		for (int x = r.x; x < r.x + r.w; x++) {
			int c = shape_at(sh, x - px + sh->hot_x, y - py + sh->hot_y);
			if (c)
				dst[(size_t)y * stride + x] = c == 1 ? 0x000000 : 0xffffff;
		}
}

/* Show this picture (a shape, or a client's surface if s). */
static void set_cursor(int shape, struct surface *s, int hot_x, int hot_y)
{
	damage(wm_cursor());
	cursor.shape = shape;
	cursor.s = s;
	cursor.hot_x = hot_x;
	cursor.hot_y = hot_y;
	damage(wm_cursor());
}

void wm_cursor_changed(struct client *c)
{
	if (pointer_in && pointer_in->c == c && drag.kind == NO_DRAG)
		set_cursor(c->cursor_shape, c->cursor, c->hot_x, c->hot_y);
}

/* ---------------------------------------------------------------- focus */

static void set_focus(struct surface *s)
{
	if (s == focus)
		return;
	struct surface *old = focus;
	focus = s;
	if (old) {
		event(old, DPY_EV_FOCUS, 0, 0);
		damage(wm_extent(root(old)));
	}
	if (s) {
		event(s, DPY_EV_FOCUS, 1, 0);
		damage(wm_extent(root(s)));
	}
}

/* The topmost window, for the keyboard when the one that had it goes. */
static struct surface *top_window(void)
{
	struct surface *s;
	TAILQ_FOREACH_REVERSE(s, &stack, surface_list, stack)
		if (s->role == DPY_TOPLEVEL)
			return s;
	return NULL;
}

/* Where a window goes in the stack: under the panels, unless it is one or full screen. */
static struct surface *stack_place(const struct surface *t)
{
	struct surface *s;
	if (t->role == DPY_PANEL || (t->state & DPY_STATE_FULLSCREEN))
		return NULL;
	TAILQ_FOREACH(s, &stack, stack)
		if (root(s)->role == DPY_PANEL && root(s) != t)
			return s;
	return NULL;
}

static void stack_insert(struct surface *s, struct surface *before)
{
	if (before)
		TAILQ_INSERT_BEFORE(before, s, stack);
	else
		TAILQ_INSERT_TAIL(&stack, s, stack);
}

/* A window and all it has to the top (or under the panels), in their order. */
static void raise(struct surface *t)
{
	struct surface *s, *tmp, *moved[64];
	int n = 0;
	TAILQ_FOREACH_SAFE(s, &stack, stack, tmp) {
		if (root(s) == t && n < 64) {
			TAILQ_REMOVE(&stack, s, stack);
			moved[n++] = s;
		}
	}
	struct surface *before = stack_place(t);
	for (int i = 0; i < n; i++) {
		stack_insert(moved[i], before);
		damage(wm_extent(moved[i]));
	}
}

/* Maximized windows fit the work area again (a panel came, went, changed). */
static void work_area_changed(void)
{
	struct surface *s;
	TAILQ_FOREACH(s, &stack, stack)
		if (s->role == DPY_TOPLEVEL && (s->state & DPY_STATE_MAXIMIZED))
			wm_set_state(s, s->state);
}

/* A panel's place: along its edge. */
static void place_panel(struct surface *s)
{
	s->r.x = 0;
	s->r.y = s->sx ? screen_h - s->r.h : 0;
	s->placed = true;
}

/* ------------------------------------------------------------- windows */

/* Popups and subsurfaces follow where their parent is. */
static void follow(struct surface *p)
{
	FOREACH_CHILD(c, p) {
		if (c->role != DPY_POPUP && c->role != DPY_SUBSURFACE)
			continue;
		if (c->mapped)
			damage(wm_extent(c));
		c->r.x = p->r.x + c->sx;
		c->r.y = p->r.y + c->sy;
		if (c->mapped)
			damage(wm_extent(c));
		follow(c);
	}
}

/* Put a surface somewhere (a new window a little below and right of the last). */
static void place(struct surface *s)
{
	if (s->parent) {
		s->r.x = s->parent->r.x + s->sx;
		s->r.y = s->parent->r.y + s->sy;
		if (s->role == DPY_POPUP) {     /* on the screen if it can be */
			if (s->r.x + s->r.w > screen_w)
				s->r.x = screen_w - s->r.w;
			if (s->r.y + s->r.h > screen_h)
				s->r.y = screen_h - s->r.h;
			if (s->r.x < 0)
				s->r.x = 0;
			if (s->r.y < 0)
				s->r.y = 0;
			s->sx = s->r.x - s->parent->r.x;
			s->sy = s->r.y - s->parent->r.y;
		}
	} else if (s->role == DPY_PANEL) {
		place_panel(s);
	} else if (!(s->state & (DPY_STATE_MAXIMIZED | DPY_STATE_FULLSCREEN))) {
		struct rect w = work_area();
		if (next_y < w.y + 48 || next_x + s->r.w + BORDER > w.x + w.w ||
		    next_y + s->r.h + BORDER > w.y + w.h)
			next_x = w.x + 48, next_y = w.y + 48;
		s->r.x = next_x;
		s->r.y = next_y;
		next_x += TITLE_H + 8;
		next_y += TITLE_H + 8;
	}
	s->placed = true;
}

static void map(struct surface *s)
{
	if (!s->placed || s->parent)
		place(s);
	if (s->role == DPY_SUBSURFACE) {
		/* Above its parent and the parts of it already there. */
		struct surface *after = s->parent, *n;
		while ((n = TAILQ_NEXT(after, stack)) && n->role == DPY_SUBSURFACE &&
		       descends(n, s->parent))
			after = n;
		TAILQ_INSERT_AFTER(&stack, after, s, stack);
	} else {
		stack_insert(s, s->role == DPY_TOPLEVEL ? stack_place(s) : NULL);
	}
	s->mapped = true;
	damage(wm_extent(s));
	if (s->role == DPY_PANEL)
		work_area_changed();
	else if (s->role != DPY_SUBSURFACE)
		set_focus(s);
	if (s->role == DPY_POPUP && grab && grab->c == s->c) {
		grab = NULL;    /* a menu opened by a press: it has the pointer now */
		pointer_moved();
	}
}

static void unmap(struct surface *s)
{
	damage(wm_extent(s));
	TAILQ_REMOVE(&stack, s, stack);
	s->mapped = false;
	if (s->role == DPY_PANEL)
		work_area_changed();
	if (pointer_in == s) {
		pointer_in = NULL;
		set_cursor(DPY_CURSOR_ARROW, NULL, 0, 0);
	}
	if (cursor.s == s)
		set_cursor(DPY_CURSOR_ARROW, NULL, 0, 0);
	if (grab == s)
		grab = NULL;
	if (drag.s == s)
		drag.kind = NO_DRAG, drag.s = NULL;
	if (last_click == s)
		last_click = NULL;
	if (focus == s) {
		focus = NULL;   /* (no FOCUS for what goes) */
		struct surface *p = root(s->parent);
		set_focus(p && p->mapped ? p : top_window());
	}
}

void wm_update(struct surface *s)
{
	bool v = visible(s);
	if (v && !s->mapped) {
		map(s);
	} else if (!v && s->mapped) {
		unmap(s);
		if (s->role == DPY_POPUP && s->buf)     /* its parent went: it is done */
			event(s, DPY_EV_CLOSE, 0, 0);
	}
	FOREACH_CHILD(c, s)
		wm_update(c);
}

void wm_gone(struct surface *s)
{
	if (s->mapped)
		unmap(s);
	if (cursor.s == s)
		set_cursor(DPY_CURSOR_ARROW, NULL, 0, 0);
}

void wm_resized(struct surface *s, struct rect old)
{
	if (drag.kind == RESIZE && drag.s == s) {       /* keep the far edges still */
		if (drag.edges & DPY_EDGE_LEFT)
			s->r.x = drag.r.x + drag.r.w - s->r.w;
		if (drag.edges & DPY_EDGE_TOP)
			s->r.y = drag.r.y + drag.r.h - s->r.h;
	}
	damage(extent_of(s, old));
	if (s->role == DPY_PANEL) {
		place_panel(s);
		if (s->mapped && s->r.h != old.h)
			work_area_changed();
	}
	damage(wm_extent(s));
	follow(s);
}

void wm_moved(struct surface *s)
{
	if (s->mapped)
		damage(wm_extent(s));
	s->r.x = s->parent->r.x + s->sx;
	s->r.y = s->parent->r.y + s->sy;
	if (s->mapped)
		damage(wm_extent(s));
	follow(s);
}

void wm_title(struct surface *s)
{
	if (s->mapped && framed(s))
		damage((struct rect){ s->r.x, s->r.y - TITLE_H, s->r.w, TITLE_H });
}

/* Send the CONFIGURE that waits, if the last has been answered. */
static void send_configure(struct surface *s)
{
	if (!s->acked || !s->want)
		return;
	unsigned flags = (root(focus) == s ? DPY_CF_FOCUSED : 0) |
			 (drag.kind == RESIZE && drag.s == s ? DPY_CF_RESIZING : 0) |
			 (s->state & DPY_STATE_MAXIMIZED ? DPY_CF_MAXIMIZED : 0) |
			 (s->state & DPY_STATE_FULLSCREEN ? DPY_CF_FULLSCREEN : 0) |
			 (s->decorated ? DPY_CF_DECORATED : 0);
	struct dpy_event e = { .type = DPY_EV_CONFIGURE, .id = s->id, .flags = flags,
			       .x = ++s->serial, .a = s->want_w, .b = s->want_h };
	s->acked = false;
	s->want = false;
	send_event(s->c, &e);
}

/* Suggest a size (0 x 0: the client's choice). */
void wm_configure(struct surface *s, int w, int h)
{
	s->want = true;
	s->want_w = w;
	s->want_h = h;
	send_configure(s);
}

/* Where a window goes for its state (when the client has answered). */
static void place_for_state(struct surface *s)
{
	struct rect g = geometry(s);
	int x = s->saved.x, y = s->saved.y;
	if (s->state & DPY_STATE_FULLSCREEN)
		x = -g.x, y = -g.y;
	else if (s->state & DPY_STATE_MAXIMIZED)
		x = work_area().x + (s->decorated ? BORDER : 0) - g.x,
		y = work_area().y + (s->decorated ? TITLE_H : 0) - g.y;
	if (s->mapped)
		damage(wm_extent(s));
	s->r.x = x;
	s->r.y = y;
	s->placed = true;
	if (s->mapped)
		damage(wm_extent(s));
	follow(s);
}

void wm_acked(struct surface *s)
{
	s->acked = true;
	if (s->place_on_ack) {
		s->place_on_ack = false;
		place_for_state(s);
	}
	send_configure(s);
}

void wm_set_state(struct surface *s, unsigned state)
{
	if (!s->state && state)
		s->saved = (struct rect){ s->r.x, s->r.y, geometry(s).w, geometry(s).h };
	if (s->mapped)
		damage(wm_extent(s));
	s->state = state;
	int w = s->saved.w, h = s->saved.h;
	if (state & DPY_STATE_FULLSCREEN) {
		w = screen_w, h = screen_h;
		if (s->mapped)
			raise(s);
	} else if (state & DPY_STATE_MAXIMIZED) {
		struct rect wa = work_area();
		w = wa.w - (s->decorated ? 2 * BORDER : 0);
		h = wa.h - (s->decorated ? TITLE_H + BORDER : 0);
	}
	s->place_on_ack = s->placed || state;
	wm_configure(s, w, h);
}

void wm_decorate(struct surface *s, bool on)
{
	if (s->mapped)
		damage(wm_extent(s));
	s->decorated = on;
	if (s->mapped)
		damage(wm_extent(s));
	if (s->state)
		wm_set_state(s, s->state);      /* (the screen's size, less or more frame) */
	else
		wm_configure(s, s->mapped ? geometry(s).w : 0, s->mapped ? geometry(s).h : 0);
}

/* A move (edges 0) or a resize, with the button the client was pressed with. */
static void start_drag(struct surface *s, unsigned edges)
{
	struct rect g = geometry(s);
	drag.kind = edges ? RESIZE : MOVE;
	drag.s = s;
	drag.edges = edges;
	drag.px = px;
	drag.py = py;
	drag.r = s->r;
	drag.w = g.w;
	drag.h = g.h;
	if (pointer_in && pointer_in != s)
		event(pointer_in, DPY_EV_LEAVE, 0, 0);
	if (pointer_in == s)
		event(s, DPY_EV_LEAVE, 0, 0);
	pointer_in = NULL;
	grab = NULL;
	set_cursor(edges ? edge_shape(edges) : DPY_CURSOR_MOVE, NULL, 0, 0);
}

bool wm_interactive(struct surface *s, unsigned edges)
{
	struct surface *t = root(s);
	if (!buttons || !grab || root(grab) != t || t->role != DPY_TOPLEVEL || !t->mapped ||
	    (t->state & (DPY_STATE_MAXIMIZED | DPY_STATE_FULLSCREEN)))
		return false;
	start_drag(t, edges);
	return true;
}

/* ------------------------------------------------------------- drawing */

static const struct font *title_font;

/* The title, cut short (…) to fit in width pixels. */
static void draw_title(struct draw *d, const char *t, int x, int y, int width, uint32_t color)
{
	char buf[TITLE_MAX + 4];
	size_t len = strlen(t);
	if (text_width(title_font, t) > width) {
		while (len > 0 && (text_width_n(title_font, t, len) +
				   text_width(title_font, "\u2026") > width ||
				   ((unsigned char)t[len] & 0xc0) == 0x80))
			len--;
		memcpy(buf, t, len);
		strcpy(buf + len, "\u2026");
		t = buf;
		len = strlen(buf);
	}
	int w = text_width_n(title_font, t, len);
	draw_text_n(d, title_font, x + (width - w) / 2, y, t, len, draw_rgb(color));
}

/*
 * A surface's shadow and frame (not its pixels), within clip.  The
 * fonts are read the first time a frame is drawn: there are none until
 * there are clients, and so files.
 */
void wm_draw_frame(const struct surface *s, uint32_t *dst, int stride, struct rect clip)
{
	if (!shadowed(s))
		return;
	struct pixmap pm = { dst, screen_w, screen_h, stride };
	struct draw d;
	draw_init(&d, &pm);
	draw_clip(&d, (struct draw_rect){ clip.x, clip.y, clip.w, clip.h });
	struct rect f = wm_frame(s), r = s->r;
	/*
	 * The shadow is cast a little down, so some of it is under the frame:
	 * it is drawn only round the frame (in four bands, above, below, left
	 * and right of it), or a translucent surface would show it.
	 */
	struct draw_rect fr = { f.x, f.y + SHADOW_DY, f.w, f.h };
	struct rect e = wm_extent(s), band[4] = {
		{ e.x, e.y, e.w, f.y - e.y },
		{ e.x, f.y + f.h, e.w, e.y + e.h - (f.y + f.h) },
		{ e.x, f.y, f.x - e.x, f.h },
		{ f.x + f.w, f.y, e.x + e.w - (f.x + f.w), f.h },
	};
	for (int i = 0; i < 4; i++) {
		struct draw_rect old = draw_clip(&d, (struct draw_rect){ band[i].x, band[i].y,
									 band[i].w, band[i].h });
		draw_shadow(&d, fr, framed(s) ? RADIUS : 4, SHADOW, SHADOW_COLOR);
		draw_unclip(&d, old);
	}
	if (!framed(s))
		return;

	bool on = root(focus) == s;
	uint32_t top = on ? TITLE_TOP : TITLE_TOP_OTHER, bottom = on ? FRAME_FOCUSED : FRAME_OTHER;
	/* Rounded at the top, square below: the title bar shades into the border. */
	draw_round_rect(&d, (struct draw_rect){ f.x, f.y, f.w, 2 * RADIUS }, RADIUS, draw_rgb(top));
	draw_gradient(&d, (struct draw_rect){ f.x, f.y + RADIUS, f.w, TITLE_H - RADIUS },
		      draw_rgb(top), draw_rgb(bottom));
	draw_fill(&d, (struct draw_rect){ f.x, r.y, BORDER, r.h + BORDER }, draw_rgb(bottom));
	draw_fill(&d, (struct draw_rect){ r.x + r.w, r.y, BORDER, r.h + BORDER }, draw_rgb(bottom));
	draw_fill(&d, (struct draw_rect){ r.x, r.y + r.h, r.w, BORDER }, draw_rgb(bottom));
	draw_fill(&d, (struct draw_rect){ f.x + RADIUS, f.y, f.w - 2 * RADIUS, 1 },
		  0x30ffffff);                  /* (a highlight along the top) */

	if (!title_font)
		title_font = font_named("sans-bold", 13);
	int base = f.y + (TITLE_H + title_font->ascent - (title_font->height -
							   title_font->ascent)) / 2;
	draw_title(&d, s->title, r.x + 2 * BUTTON_W, base, r.w - 4 * BUTTON_W,
		   on ? TITLE_TEXT : TITLE_TEXT_OTHER);

	/* The buttons: close (a cross) and maximize (a square, or two), in circles. */
	float cy = f.y + TITLE_H / 2.0f, cx = r.x + r.w - BUTTON_W / 2.0f, mx = cx - BUTTON_W;
	draw_circle(&d, cx, cy, 7, draw_rgb(on ? CLOSE_COLOR : BUTTON_OTHER));
	draw_circle(&d, mx, cy, 7, draw_rgb(on ? MAXIMIZE_COLOR : BUTTON_OTHER));
	uint32_t mark = on ? 0xb0202530 : 0xa0262b35;
	draw_line(&d, cx - 2.5f, cy - 2.5f, cx + 2.5f, cy + 2.5f, 1.4f, mark);
	draw_line(&d, cx - 2.5f, cy + 2.5f, cx + 2.5f, cy - 2.5f, 1.4f, mark);
	if (s->state & DPY_STATE_MAXIMIZED) {
		draw_box(&d, (struct draw_rect){ (int)mx - 3, (int)cy - 1, 5, 5 }, 1, mark);
		draw_box(&d, (struct draw_rect){ (int)mx - 1, (int)cy - 3, 5, 5 }, 1, mark);
	} else {
		draw_box(&d, (struct draw_rect){ (int)mx - 3, (int)cy - 3, 7, 7 }, 1, mark);
	}
}

/* ---------------------------------------------------------------- input */

/* What is at x, y: the topmost surface there, and which part of it. */
static struct surface *hit(int x, int y, int *part, unsigned *edges)
{
	struct surface *s;
	*edges = 0;
	TAILQ_FOREACH_REVERSE(s, &stack, surface_list, stack) {
		struct rect f = wm_frame(s);
		if (!rect_in(f, x, y))
			continue;
		if (rect_in(s->r, x, y)) {
			*part = CONTENT;
			return s;
		}
		if (!(s->state & DPY_STATE_MAXIMIZED))
			*edges = (x < s->r.x ? DPY_EDGE_LEFT : 0) |
				 (x >= s->r.x + s->r.w ? DPY_EDGE_RIGHT : 0) |
				 (y < f.y + BORDER ? DPY_EDGE_TOP : 0) |
				 (y >= s->r.y + s->r.h ? DPY_EDGE_BOTTOM : 0);
		int from_right = s->r.x + s->r.w - x;  /* (in the title bar, if y is) */
		if (*edges)
			*part = EDGE;
		else if (y >= s->r.y || from_right <= 0 || from_right > 2 * BUTTON_W)
			*part = TITLE;  /* (a maximized window's borders too) */
		else
			*part = from_right <= BUTTON_W ? CLOSE : MAXIMIZE;
		return s;
	}
	*part = NOWHERE;
	return NULL;
}

/* The pointer moved (or what is under it did): tell whoever has it. */
static void pointer_moved(void)
{
	int part;
	unsigned edges;
	struct surface *s = grab, *under = NULL;
	if (!s && (under = hit(px, py, &part, &edges)) && part == CONTENT)
		s = under;
	if (s != pointer_in) {
		if (pointer_in)
			event(pointer_in, DPY_EV_LEAVE, 0, 0);
		if (s)
			event(s, DPY_EV_ENTER, 0, 0);
		pointer_in = s;
	} else if (s) {
		event(s, DPY_EV_MOTION, 0, 0);
	}
	if (s)
		set_cursor(s->c->cursor_shape, s->c->cursor, s->c->hot_x, s->c->hot_y);
	else
		set_cursor(under && part == EDGE ? edge_shape(edges) : DPY_CURSOR_ARROW, NULL, 0, 0);
}

static int clamp(int v, int lo, int hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

/* Carry on with a move or a resize. */
static void dragged(void)
{
	struct surface *s = drag.s;
	int mx = px - drag.px, my = py - drag.py;
	if (drag.kind == MOVE) {
		struct rect g = geometry(s);
		damage(wm_extent(s));
		/* Some of the top stays on the screen, to drag it back by. */
		s->r.x = clamp(drag.r.x + mx, 64 - g.x - g.w, screen_w - 64 - g.x);
		struct rect wa = work_area();
		s->r.y = clamp(drag.r.y + my, wa.y + (framed(s) ? TITLE_H : 0) - g.y,
			       wa.y + wa.h - 8 - g.y);
		damage(wm_extent(s));
		follow(s);
		return;
	}
	int w = drag.w, h = drag.h;
	int min_w = s->min_w > MIN_SIZE ? s->min_w : MIN_SIZE;
	int min_h = s->min_h > MIN_SIZE ? s->min_h : MIN_SIZE;
	if (drag.edges & DPY_EDGE_LEFT)
		w -= mx;
	if (drag.edges & DPY_EDGE_RIGHT)
		w += mx;
	if (drag.edges & DPY_EDGE_TOP)
		h -= my;
	if (drag.edges & DPY_EDGE_BOTTOM)
		h += my;
	wm_configure(s, clamp(w, min_w, screen_w), clamp(h, min_h, screen_h));
}

static void motion(void)
{
	damage(wm_cursor());
	px = clamp(px + dx, 0, screen_w - 1);
	py = clamp(py + dy, 0, screen_h - 1);
	dx = dy = 0;
	damage(wm_cursor());
	if (drag.kind != NO_DRAG)
		dragged();
	else
		pointer_moved();
}

/* Close every popup (a click went elsewhere); true if there were any. */
static bool close_popups(void)
{
	struct surface *s;
	bool any = false;
	TAILQ_FOREACH(s, &stack, stack) {
		if (s->role == DPY_POPUP) {
			event(s, DPY_EV_CLOSE, 0, 0);
			any = true;
		}
	}
	return any;
}

static void toggle_maximized(struct surface *s)
{
	wm_set_state(s, s->state ^ DPY_STATE_MAXIMIZED);
}

static void release(unsigned code)
{
	if (drag.kind != NO_DRAG) {
		if (buttons)
			return;
		struct surface *s = drag.s;
		bool resized = drag.kind == RESIZE;
		drag.kind = NO_DRAG;
		drag.s = NULL;
		if (resized)            /* the last size, no longer resizing */
			wm_configure(s, s->want ? s->want_w : geometry(s).w,
				     s->want ? s->want_h : geometry(s).h);
		pointer_moved();
	} else if (grab) {
		event(grab, DPY_EV_BUTTON, code, 0);
		if (!buttons) {
			grab = NULL;
			pointer_moved();
		}
	} else if (pointer_in && pointer_in->role == DPY_POPUP) {
		event(pointer_in, DPY_EV_BUTTON, code, 0);      /* (the press opened it) */
	}
}

static void press(unsigned code)
{
	if (grab) {                     /* another button, during a grab */
		event(grab, DPY_EV_BUTTON, code, 1);
		return;
	}
	if (drag.kind != NO_DRAG)
		return;
	int part;
	unsigned edges;
	struct surface *s = hit(px, py, &part, &edges);
	if ((!s || s->role != DPY_POPUP) && close_popups())
		return;                 /* the click only closes the menu */
	if (!s)
		return;
	struct surface *t = root(s);
	if (t->role == DPY_TOPLEVEL && s->role != DPY_POPUP) {
		raise(t);
		set_focus(t);
	}
	bool alt = (kbd.mods & KBD_ALT) && t->role == DPY_TOPLEVEL &&
		   !(t->state & (DPY_STATE_MAXIMIZED | DPY_STATE_FULLSCREEN));
	if (code != BTN_LEFT && part != CONTENT)
		return;
	if (part == CONTENT && !alt) {
		grab = s;
		pointer_moved();
		event(s, DPY_EV_BUTTON, code, 1);
	} else if (part == TITLE || alt) {
		uint64_t now = sys_clock();
		if (part == TITLE && last_click == t && now - last_click_time < DOUBLE_CLICK_NS) {
			last_click = NULL;
			toggle_maximized(t);
		} else {
			last_click = t;
			last_click_time = now;
			if (!(t->state & DPY_STATE_MAXIMIZED))
				start_drag(t, 0);
		}
	} else if (part == EDGE) {
		start_drag(t, edges);
	} else if (part == CLOSE) {
		event(t, DPY_EV_CLOSE, 0, 0);
	} else if (part == MAXIMIZE) {
		toggle_maximized(t);
	}
}

static void button(unsigned code, bool down)
{
	unsigned bit = 1u << (code - BTN_LEFT);
	if (down == !!(buttons & bit))
		return;
	buttons ^= bit;
	if (down)
		press(code);
	else
		release(code);
}

static void key(const struct input_event *e)
{
	struct kbd_key k = { 0 };
	bool typed = kbd_event(&kbd, e, &k);
	if (typed && e->code == KEY_TAB && (k.mods & (KBD_ALT | KBD_CTRL)) == KBD_ALT) {
		struct surface *s;
		TAILQ_FOREACH(s, &stack, stack) {       /* the bottom window to the top */
			if (s->role == DPY_TOPLEVEL && s != root(focus)) {
				raise(s);
				set_focus(s);
				pointer_moved();
				break;
			}
		}
		return;
	}
	if (!focus)
		return;
	struct dpy_event ev = { .type = DPY_EV_KEY, .id = focus->id, .a = e->code,
				.b = e->value, .flags = kbd.mods };
	if (typed && k.ch) {
		size_t n = 0;
		if (k.dead)
			n = kbd_utf8(k.dead, ev.text);
		kbd_utf8(k.ch, ev.text + n);
	}
	send_event(focus->c, &ev);
}

void wm_input(const struct input_event *e)
{
	switch (e->type) {
	case EV_REL:
		if (e->code == REL_X)
			dx += e->value;
		else if (e->code == REL_Y)
			dy += e->value;
		else if (e->code == REL_WHEEL && (grab ? grab : pointer_in))
			event(grab ? grab : pointer_in, DPY_EV_SCROLL, e->value, 0);
		break;
	case EV_SYN:
		if (dx || dy)
			motion();
		break;
	case EV_KEY:
		if (dx || dy)
			motion();
		if (e->code >= BTN_LEFT && e->code < BTN_LEFT + 8)
			button(e->code, e->value != 0);
		else if (e->code < BTN_LEFT)
			key(e);
		break;
	}
}

/* The screen is ours (or not): nothing is held from before. */
void wm_active(bool on)
{
	(void)on;
	buttons = 0;
	grab = NULL;
	drag.kind = NO_DRAG;
	drag.s = NULL;
	dx = dy = 0;
}

void wm_init(void)
{
	px = screen_w / 2;
	py = screen_h / 2;
}
