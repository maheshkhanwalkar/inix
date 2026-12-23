/*
 * Windows and the pointer.
 *
 * A toplevel surface is put in a frame: a title bar, with its title and
 * a close button, and a border.  Dragging the title bar moves the
 * window, and dragging the border resizes it: the display suggests sizes
 * (CONFIGURE), the client draws them, and the window follows what it
 * commits, so it is never seen at a size it has not drawn.  A click
 * raises a window and gives it the keyboard; so does being new.  Alt-drag
 * moves a window from anywhere in it, and Alt-Tab raises the one at the
 * bottom.  A popup has no frame: it is placed from its parent's corner,
 * and a click outside it closes it (its client is sent CLOSE, and
 * destroys it); while it is up it has the keyboard.
 *
 * The pointer goes to the surface under it, in that surface's own
 * coordinates.  While a button is held it stays with the surface the
 * press was in (an implicit grab), so that a drag ends where it began.
 * The display draws the pointer itself, above everything.
 */
#include <string.h>
#include "../../sys/dev/wsfont/wsfont.h"
#include "display.h"

#define TITLE_H         24      /* the title bar, above a window */
#define BORDER          4       /* round the rest of it */
#define CLOSE_W         24      /* the close button, at the right of the title bar */
#define MIN_SIZE        32      /* the smallest a window is resized to */

#define FRAME_FOCUSED   0x5e81ac
#define FRAME_OTHER     0x4c566a
#define TITLE_TEXT      0xeceff4

/* Where in a surface (hit()). */
enum { NOWHERE, CONTENT, TITLE, CLOSE, EDGE };
#define EDGE_L  1
#define EDGE_R  2
#define EDGE_T  4
#define EDGE_B  8

struct surface *focus;
static int px, py;                      /* the pointer */
static int dx, dy;                      /* motion not yet acted on (until EV_SYN) */
static unsigned buttons;                /* held: 1 << (BTN_* - BTN_LEFT) */
static struct surface *pointer_in;      /* has the pointer (ENTER sent) */
static struct surface *grab;            /* has it while buttons are held */
static int next_x = 48, next_y = 48;    /* where the next window goes */

static struct {
	enum { NO_DRAG, MOVE, RESIZE } kind;
	struct surface *s;
	unsigned edges;                 /* RESIZE: which ones are dragged */
	int px, py;                     /* the pointer when it began */
	struct rect r;                  /* the surface then */
} drag;

static struct rect frame_of(int role, struct rect r)
{
	if (role != DPY_TOPLEVEL)
		return r;
	return (struct rect){ r.x - BORDER, r.y - TITLE_H, r.w + 2 * BORDER,
			      r.h + TITLE_H + BORDER };
}

struct rect wm_frame(const struct surface *s)
{
	return frame_of(s->role, s->r);
}

static struct surface *toplevel_of(struct surface *s)
{
	while (s && s->role != DPY_TOPLEVEL)
		s = s->parent;
	return s;
}

static void event(struct surface *s, uint16_t type, uint32_t a, uint32_t b)
{
	struct dpy_event e = { .type = type, .id = s->id, .a = a, .b = b,
			       .x = px - s->r.x, .y = py - s->r.y };
	send_event(s->c, &e);
}

/* ---------------------------------------------------------------- windows */

static void set_focus(struct surface *s)
{
	if (s == focus)
		return;
	struct surface *old = focus;
	focus = s;
	if (old) {
		event(old, DPY_EV_FOCUS, 0, 0);
		damage(wm_frame(toplevel_of(old) ? toplevel_of(old) : old));
	}
	if (s) {
		event(s, DPY_EV_FOCUS, 1, 0);
		damage(wm_frame(toplevel_of(s) ? toplevel_of(s) : s));
	}
}

static void raise(struct surface *s)
{
	if (s != TAILQ_LAST(&stack, surface_list)) {
		TAILQ_REMOVE(&stack, s, stack);
		TAILQ_INSERT_TAIL(&stack, s, stack);
		damage(wm_frame(s));
	}
}

/* A new window: a place a little below and right of the last one. */
static void place(struct surface *s)
{
	if (s->role == DPY_POPUP) {     /* r.x, r.y: from the parent, until now */
		struct surface *p = s->parent;
		s->r.x += p->r.x;
		s->r.y += p->r.y;
		if (s->r.x + s->r.w > screen_w)
			s->r.x = screen_w - s->r.w;
		if (s->r.y + s->r.h > screen_h)
			s->r.y = screen_h - s->r.h;
	} else {
		if (next_x + s->r.w + BORDER > screen_w || next_y + s->r.h + BORDER > screen_h)
			next_x = next_y = 48;
		s->r.x = next_x;
		s->r.y = next_y;
		next_x += TITLE_H + 8;
		next_y += TITLE_H + 8;
	}
	if (s->r.x < 0)
		s->r.x = 0;
	if (s->r.y < 0)
		s->r.y = 0;
	s->placed = true;
}

void wm_map(struct surface *s)
{
	if (!s->placed)
		place(s);
	TAILQ_INSERT_TAIL(&stack, s, stack);
	damage(wm_frame(s));
	set_focus(s);
}

void wm_unmap(struct surface *s)
{
	damage(wm_frame(s));
	TAILQ_REMOVE(&stack, s, stack);
	if (pointer_in == s)
		pointer_in = NULL;
	if (grab == s)
		grab = NULL;
	if (drag.s == s)
		drag.kind = NO_DRAG, drag.s = NULL;
	if (focus == s) {
		focus = NULL;   /* (no FOCUS for what goes) */
		struct surface *next = s->parent && s->parent->buf ? s->parent : NULL;
		if (!next)
			TAILQ_FOREACH_REVERSE(next, &stack, surface_list, stack)
				if (next->role == DPY_TOPLEVEL)
					break;
		set_focus(next);
	}
}

void wm_resized(struct surface *s, struct rect old)
{
	if (drag.kind == RESIZE && drag.s == s) {   /* keep the far edges still */
		if (drag.edges & EDGE_L)
			s->r.x = drag.r.x + drag.r.w - s->r.w;
		if (drag.edges & EDGE_T)
			s->r.y = drag.r.y + drag.r.h - s->r.h;
	}
	damage(frame_of(s->role, old));
	damage(wm_frame(s));
}

void wm_title(struct surface *s)
{
	if (s->role == DPY_TOPLEVEL && s->buf)
		damage((struct rect){ s->r.x, s->r.y - TITLE_H, s->r.w, TITLE_H });
}

/* Suggest a size (0 x 0: the client's choice), once the last is answered. */
void wm_configure(struct surface *s, int w, int h)
{
	if (!s->acked) {
		s->want_w = w;
		s->want_h = h;
		s->want = true;
		return;
	}
	unsigned flags = (toplevel_of(focus) == s ? DPY_CF_FOCUSED : 0) |
			 (drag.kind == RESIZE && drag.s == s ? DPY_CF_RESIZING : 0);
	struct dpy_event e = { .type = DPY_EV_CONFIGURE, .id = s->id, .flags = flags,
			       .x = ++s->serial, .a = w, .b = h };
	s->acked = false;
	s->want = false;
	send_event(s->c, &e);
}

void wm_acked(struct surface *s)
{
	s->acked = true;
	if (s->want)
		wm_configure(s, s->want_w, s->want_h);
}

/* ------------------------------------------------------------- drawing */

static void fill(uint32_t *dst, int stride, struct rect r, struct rect clip, uint32_t color)
{
	r = rect_and(r, clip);
	for (int y = r.y; y < r.y + r.h; y++)
		for (int x = r.x; x < r.x + r.w; x++)
			dst[(size_t)y * stride + x] = color;
}

/* Next character of UTF-8 text (Latin-1 is all the font has: others are '?'). */
static unsigned next_char(const char **p)
{
	const unsigned char *s = (const unsigned char *)*p;
	unsigned c = *s++;
	if (c >= 0x80) {
		int n = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : 1;
		c &= 0x3f >> n;
		while (n-- && (*s & 0xc0) == 0x80)
			c = c << 6 | (*s++ & 0x3f);
		if (c > 0xff)
			c = '?';
	}
	*p = (const char *)s;
	return c;
}

static void text(uint32_t *dst, int stride, int x, int y, int max_x, const char *t,
		 struct rect clip, uint32_t color)
{
	while (*t && x + FONT_WIDTH <= max_x) {
		const unsigned char *g = spleen8x16[next_char(&t)];
		for (int row = 0; row < FONT_HEIGHT; row++)
			for (int col = 0; col < FONT_WIDTH; col++)
				if ((g[row] & (0x80 >> col)) && rect_in(clip, x + col, y + row))
					dst[(size_t)(y + row) * stride + x + col] = color;
		x += FONT_WIDTH;
	}
}

/* A toplevel's frame (not its pixels) within clip. */
void wm_draw_frame(const struct surface *s, uint32_t *dst, int stride, struct rect clip)
{
	if (s->role != DPY_TOPLEVEL)
		return;
	struct rect f = wm_frame(s), r = s->r;
	uint32_t color = toplevel_of(focus) == s ? FRAME_FOCUSED : FRAME_OTHER;
	fill(dst, stride, (struct rect){ f.x, f.y, f.w, TITLE_H }, clip, color);
	fill(dst, stride, (struct rect){ f.x, r.y, BORDER, r.h + BORDER }, clip, color);
	fill(dst, stride, (struct rect){ r.x + r.w, r.y, BORDER, r.h + BORDER }, clip, color);
	fill(dst, stride, (struct rect){ r.x, r.y + r.h, r.w, BORDER }, clip, color);

	int ty = f.y + (TITLE_H - FONT_HEIGHT) / 2;
	text(dst, stride, r.x + 4, ty, r.x + r.w - CLOSE_W, s->title, clip, TITLE_TEXT);

	/* The close button: an X. */
	int cx = r.x + r.w - CLOSE_W + 7, cy = f.y + 7;
	for (int i = 0; i < 10; i++)
		for (int t = 0; t < 2; t++) {
			if (rect_in(clip, cx + i + t, cy + i))
				dst[(size_t)(cy + i) * stride + cx + i + t] = TITLE_TEXT;
			if (rect_in(clip, cx + 9 - i + t, cy + i))
				dst[(size_t)(cy + i) * stride + cx + 9 - i + t] = TITLE_TEXT;
		}
}

static const char *const arrow[] = {
	"X          ",
	"XX         ",
	"X.X        ",
	"X..X       ",
	"X...X      ",
	"X....X     ",
	"X.....X    ",
	"X......X   ",
	"X.......X  ",
	"X........X ",
	"X.....XXXXX",
	"X..X..X    ",
	"X.X X..X   ",
	"XX  X..X   ",
	"X    X..X  ",
	"     X..X  ",
	"      XX   ",
};
#define ARROW_W 11
#define ARROW_H 17

struct rect wm_cursor(void)
{
	return (struct rect){ px, py, ARROW_W, ARROW_H };
}

void wm_draw_cursor(uint32_t *dst, int stride, struct rect clip)
{
	struct rect r = rect_and(wm_cursor(), clip);
	for (int y = r.y; y < r.y + r.h; y++)
		for (int x = r.x; x < r.x + r.w; x++) {
			char c = arrow[y - py][x - px];
			if (c != ' ')
				dst[(size_t)y * stride + x] = c == 'X' ? 0x000000 : 0xffffff;
		}
}

/* ---------------------------------------------------------------- input */

/* What is at x, y: the topmost surface there, and which part of it. */
static struct surface *hit(int x, int y, int *part, unsigned *edges)
{
	struct surface *s;
	*edges = 0;
	TAILQ_FOREACH_REVERSE(s, &stack, surface_list, stack) {
		if (!rect_in(wm_frame(s), x, y))
			continue;
		if (rect_in(s->r, x, y)) {
			*part = CONTENT;
			return s;
		}
		struct rect f = wm_frame(s);
		*edges = (x < s->r.x ? EDGE_L : 0) | (x >= s->r.x + s->r.w ? EDGE_R : 0) |
			 (y < f.y + BORDER ? EDGE_T : 0) | (y >= s->r.y + s->r.h ? EDGE_B : 0);
		*part = *edges ? EDGE : x >= s->r.x + s->r.w - CLOSE_W ? CLOSE : TITLE;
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
	struct surface *s = grab;
	if (!s && (s = hit(px, py, &part, &edges)) && part != CONTENT)
		s = NULL;
	if (s != pointer_in) {
		if (pointer_in)
			event(pointer_in, DPY_EV_LEAVE, 0, 0);
		if (s)
			event(s, DPY_EV_ENTER, 0, 0);
		pointer_in = s;
	} else if (s) {
		event(s, DPY_EV_MOTION, 0, 0);
	}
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
		damage(wm_frame(s));
		/* Some of the title bar stays on the screen, to drag it back by. */
		s->r.x = clamp(drag.r.x + mx, 64 - s->r.w, screen_w - 64);
		s->r.y = clamp(drag.r.y + my, TITLE_H, screen_h - 8);
		damage(wm_frame(s));
		return;
	}
	int w = drag.r.w, h = drag.r.h;
	int min_w = s->min_w > MIN_SIZE ? s->min_w : MIN_SIZE;
	int min_h = s->min_h > MIN_SIZE ? s->min_h : MIN_SIZE;
	if (drag.edges & EDGE_L)
		w -= mx;
	if (drag.edges & EDGE_R)
		w += mx;
	if (drag.edges & EDGE_T)
		h -= my;
	if (drag.edges & EDGE_B)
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

static void button(unsigned code, bool down)
{
	unsigned bit = 1u << (code - BTN_LEFT);
	if (down == !!(buttons & bit))
		return;
	buttons ^= bit;
	if (!down) {
		if (drag.kind != NO_DRAG) {
			if (!buttons) {
				struct surface *s = drag.s;
				bool resized = drag.kind == RESIZE;
				drag.kind = NO_DRAG;
				if (resized)    /* the last size, no longer resizing */
					wm_configure(s, s->want ? s->want_w : s->r.w,
						     s->want ? s->want_h : s->r.h);
				pointer_moved();
			}
		} else if (grab) {
			event(grab, DPY_EV_BUTTON, code, 0);
			if (!buttons) {
				grab = NULL;
				pointer_moved();
			}
		}
		return;
	}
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
	if (s->role == DPY_TOPLEVEL) {
		raise(s);
		set_focus(s);
	}
	bool alt = (kbd.mods & KBD_ALT) && s->role == DPY_TOPLEVEL;
	if (code == BTN_LEFT && (part == TITLE || alt)) {
		drag = (typeof(drag)){ MOVE, s, 0, px, py, s->r };
	} else if (code == BTN_LEFT && part == EDGE) {
		drag = (typeof(drag)){ RESIZE, s, edges, px, py, s->r };
	} else if (code == BTN_LEFT && part == CLOSE) {
		event(s, DPY_EV_CLOSE, 0, 0);
	} else if (part == CONTENT) {
		grab = s;
		pointer_moved();
		event(s, DPY_EV_BUTTON, code, 1);
	}
}

static void key(const struct input_event *e)
{
	struct kbd_key k = { 0 };
	bool typed = kbd_event(&kbd, e, &k);
	if (typed && e->code == KEY_TAB && (k.mods & (KBD_ALT | KBD_CTRL)) == KBD_ALT) {
		struct surface *s;
		TAILQ_FOREACH(s, &stack, stack) {       /* the bottom window to the top */
			if (s->role == DPY_TOPLEVEL && s != toplevel_of(focus)) {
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
