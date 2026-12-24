/*
 * libui: buttons, check boxes, entries, scrollbars, lists, menus, and
 * the keyboard's focus among them (see <inix/ui.h>).
 */
#include <stdlib.h>
#include <string.h>
#include <inix/input.h>
#include <inix/kbd.h>
#include <inix/sys.h>
#include <inix/ui.h>

#define RADIUS          6       /* of buttons' and entries' corners */
#define PAD             10      /* text from their edges */
#define MENU_ROW        28      /* an item of a menu */
#define MENU_LINE       9       /* a line between items */
#define MENU_PAD        5       /* round the items */
#define MENU_SIZE       14      /* its font */

const struct font *ui_font(float px)
{
	return font_named("sans", px);
}

const struct font *ui_bold(float px)
{
	return font_named("sans-bold", px);
}

static bool inside(struct draw_rect r, int x, int y)
{
	return x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h;
}

/* The baseline for text of font f centred in a box from y, h high. */
static int baseline(const struct font *f, int y, int h)
{
	return y + (h + f->ascent - (f->height - f->ascent)) / 2;
}

void ui_label(struct draw *d, const struct font *f, struct draw_rect r, const char *text,
	      bool centre, uint32_t color)
{
	int x = centre ? r.x + (r.w - text_width(f, text)) / 2 : r.x;
	draw_text(d, f, x, baseline(f, r.y, r.h), text, color);
}

/* Space or Enter: what presses a button or checks a box. */
static bool is_press(const struct gui_key *k)
{
	return k->code == KEY_SPACE || k->code == KEY_ENTER || k->code == KEY_KPENTER;
}

/* The keyboard's mark: an accent ring just outside r, a gap between. */
static void focus_ring(struct draw *d, struct draw_rect r, int radius)
{
	struct draw_path p;
	draw_path_init(&p);
	draw_path_rect(&p, r.x - 2.5f, r.y - 2.5f, r.w + 5, r.h + 5, radius + 2.5f);
	draw_stroke_path(d, &p, 2, UI_ACCENT);
	draw_path_free(&p);
}

/* ------------------------------------------------------------- buttons */

void ui_button_draw(struct draw *d, const struct ui_button *b)
{
	uint32_t bg, fg = b->primary ? UI_ON_ACCENT : UI_TEXT;
	if (b->primary)
		bg = b->down ? UI_ACCENT_DARK : b->hot ? 0xff9fd0de : UI_ACCENT;
	else
		bg = b->down ? UI_SURFACE : b->hot ? UI_RAISED : UI_SURFACE;
	if (b->focused)                 /* a ring round it, a gap between */
		focus_ring(d, b->r, RADIUS);
	if (!b->primary)
		draw_round_rect(d, b->r, RADIUS, UI_LINE);
	struct draw_rect in = b->primary ? b->r : (struct draw_rect){ b->r.x + 1, b->r.y + 1,
								      b->r.w - 2, b->r.h - 2 };
	draw_round_rect(d, in, RADIUS - 1, bg);
	ui_label(d, ui_bold(13), b->r, b->label, true, fg);
}

int ui_button_key(struct ui_button *b, const struct gui_key *k)
{
	return k->value == 1 && is_press(k) ? UI_ACTIVATE : 0;
}

int ui_button_pointer(struct ui_button *b, const struct gui_pointer *p)
{
	bool hot = b->hot, down = b->down;
	int r = 0;
	switch (p->type) {
	case GUI_ENTER:
	case GUI_MOTION:
		b->hot = inside(b->r, p->x, p->y);
		break;
	case GUI_LEAVE:
		b->hot = false;
		break;
	case GUI_BUTTON:
		if (p->button != BTN_LEFT)
			break;
		b->hot = inside(b->r, p->x, p->y);
		if (p->down) {
			b->down = b->hot;
		} else {
			if (b->down && b->hot)
				r |= UI_ACTIVATE;
			b->down = false;
		}
		break;
	}
	if (hot != b->hot || down != b->down)
		r |= UI_REDRAW;
	return r;
}

/* ------------------------------------------------------------- entries */

#define DOT     "\xe2\x80\xa2"          /* U+2022, what a secret's characters show */
#define CTRL(c) (KEY_A + ((c) - 'a'))   /* (HID codes: a to z in a row) */

/* How wide the first n bytes of e look. */
static int shown_width(const struct font *f, const struct ui_entry *e, size_t n)
{
	if (!e->secret)
		return text_width_n(f, e->text, n);
	int chars = 0;
	for (size_t i = 0; i < n; i++)
		chars += ((unsigned char)e->text[i] & 0xc0) != 0x80;
	return chars * text_width(f, DOT);
}

/* Where the text starts: scrolled left, if need be, so that the cursor shows. */
static int text_x(const struct font *f, const struct ui_entry *e)
{
	int cx = shown_width(f, e, e->cursor), room = e->r.w - 2 * PAD;
	return e->r.x + PAD - (cx > room ? cx - room : 0);
}

/* The selection, [*from, *to); false if none. */
static bool selection(const struct ui_entry *e, size_t *from, size_t *to)
{
	*from = e->anchor < e->cursor ? e->anchor : e->cursor;
	*to = e->anchor < e->cursor ? e->cursor : e->anchor;
	return *from != *to;
}

void ui_entry_draw(struct draw *d, const struct ui_entry *e)
{
	const struct font *f = ui_font(14);
	draw_round_rect(d, e->r, RADIUS, e->focused ? UI_ACCENT : UI_LINE);
	struct draw_rect in = { e->r.x + (e->focused ? 2 : 1), e->r.y + (e->focused ? 2 : 1),
				e->r.w - (e->focused ? 4 : 2), e->r.h - (e->focused ? 4 : 2) };
	draw_round_rect(d, in, RADIUS - 1, UI_SURFACE);

	struct draw_rect old = draw_clip(d, (struct draw_rect){ e->r.x + PAD / 2, e->r.y,
								e->r.w - PAD, e->r.h });
	int y = baseline(f, e->r.y, e->r.h), x = text_x(f, e);
	size_t from, to;
	if (selection(e, &from, &to)) {
		int x0 = x + shown_width(f, e, from), x1 = x + shown_width(f, e, to);
		draw_fill(d, (struct draw_rect){ x0, y - f->ascent + 1, x1 - x0, f->height - 1 },
			  e->focused ? UI_ACCENT_DARK : UI_LINE);
	}
	if (!e->len && e->placeholder && !e->focused) {
		draw_text(d, f, x, y, e->placeholder, UI_DIM);
	} else if (e->secret) {
		int px = x;
		for (size_t i = 0; i < e->len; i++)
			if (((unsigned char)e->text[i] & 0xc0) != 0x80)
				px = draw_text(d, f, px, y, DOT, UI_TEXT);
	} else {
		draw_text_n(d, f, x, y, e->text, e->len, UI_TEXT);
	}
	if (e->focused)
		draw_fill(d, (struct draw_rect){ x + shown_width(f, e, e->cursor),
						 y - f->ascent + 2, 2, f->height - 3 }, UI_ACCENT);
	draw_unclip(d, old);
}

/* Where the character before (back) or after byte i starts. */
static size_t step(const struct ui_entry *e, size_t i, bool back)
{
	if (back) {
		while (i > 0 && ((unsigned char)e->text[--i] & 0xc0) == 0x80)
			;
	} else if (i < e->len) {
		while (++i < e->len && ((unsigned char)e->text[i] & 0xc0) == 0x80)
			;
	}
	return i;
}

/* Take out bytes [from, to); the cursor goes there. */
static void cut(struct ui_entry *e, size_t from, size_t to)
{
	memmove(e->text + from, e->text + to, e->len - to);
	e->len -= to - from;
	memset(e->text + e->len, 0, to - from);
	e->cursor = e->anchor = from;
}

/* Take out what is selected; false if nothing was. */
static bool cut_selection(struct ui_entry *e)
{
	size_t from, to;
	if (!selection(e, &from, &to))
		return false;
	cut(e, from, to);
	return true;
}

int ui_entry_insert(struct ui_entry *e, const char *text, size_t len)
{
	bool replaced = cut_selection(e);
	size_t n = 0;
	while (n < len && text[n] != '\n' && text[n] != '\r')
		n++;
	while (e->len + n >= UI_ENTRY_MAX)      /* (what fits, in whole characters) */
		for (n--; n > 0 && ((unsigned char)text[n] & 0xc0) == 0x80; n--)
			;
	size_t at = e->cursor;
	memmove(e->text + at + n, e->text + at, e->len - at);
	for (size_t i = 0; i < n; i++)          /* (tabs and such as spaces) */
		e->text[at + i] = (unsigned char)text[i] < 0x20 || text[i] == 0x7f ? ' ' : text[i];
	e->len += n;
	e->cursor = e->anchor = at + n;
	return n || replaced ? UI_REDRAW | UI_CHANGE : 0;
}

void ui_entry_set(struct ui_entry *e, const char *text)
{
	ui_entry_clear(e);
	ui_entry_insert(e, text, strlen(text));
}

static void pasted(const char *text, size_t len, void *arg)
{
	struct ui_entry *e = arg;
	if (text && ui_entry_insert(e, text, len))
		gui_damage(e->win, e->r);
}

/* Ctrl-C (and Ctrl-X): what is selected, to the clipboard. */
static bool copy(struct ui_entry *e)
{
	size_t from, to;
	if (!e->win || e->secret || !selection(e, &from, &to))
		return false;
	gui_copy(gui_of(e->win), e->text + from, to - from);
	return true;
}

/* Move the cursor to i: with Shift, the selection grows; without, it goes. */
static int move(struct ui_entry *e, size_t i, bool shift)
{
	size_t cursor = e->cursor, anchor = e->anchor;
	e->cursor = i;
	if (!shift)
		e->anchor = i;
	return e->cursor != cursor || e->anchor != anchor ? UI_REDRAW : 0;
}

int ui_entry_key(struct ui_entry *e, const struct gui_key *k)
{
	if (!k->value)
		return 0;
	bool shift = k->mods & KBD_SHIFT, ctrl = k->mods & KBD_CTRL;
	size_t from, to;
	bool sel = selection(e, &from, &to);
	switch (k->code) {
	case KEY_ENTER:
	case KEY_KPENTER:
		return UI_ACTIVATE;
	case KEY_BACKSPACE:
		if (cut_selection(e))
			return UI_REDRAW | UI_CHANGE;
		if (!e->cursor)
			return 0;
		cut(e, step(e, e->cursor, true), e->cursor);
		return UI_REDRAW | UI_CHANGE;
	case KEY_DELETE:
		if (cut_selection(e))
			return UI_REDRAW | UI_CHANGE;
		if (e->cursor == e->len)
			return 0;
		cut(e, e->cursor, step(e, e->cursor, false));
		return UI_REDRAW | UI_CHANGE;
	case KEY_LEFT:          /* (a selection: to its start) */
		return move(e, sel && !shift ? from : step(e, e->cursor, true), shift);
	case KEY_RIGHT:
		return move(e, sel && !shift ? to : step(e, e->cursor, false), shift);
	case KEY_HOME:
		return move(e, 0, shift);
	case KEY_END:
		return move(e, e->len, shift);
	}
	if (ctrl) {
		switch (k->code) {
		case CTRL('a'):
			e->anchor = 0;
			return move(e, e->len, true);
		case CTRL('c'):
			copy(e);
			return 0;
		case CTRL('x'):
			return copy(e) && cut_selection(e) ? UI_REDRAW | UI_CHANGE : 0;
		case CTRL('v'):
			if (e->win)
				gui_paste(gui_of(e->win), pasted, e);
			return 0;
		case CTRL('u'):
			ui_entry_clear(e);
			return UI_REDRAW | UI_CHANGE;
		}
		return 0;
	}
	size_t n = strlen(k->text);
	if (!n || (unsigned char)k->text[0] < 0x20 || k->text[0] == 0x7f)
		return 0;
	return ui_entry_insert(e, k->text, n);
}

/* The byte offset whose place is nearest x. */
static size_t offset_at(const struct ui_entry *e, int x)
{
	const struct font *f = ui_font(14);
	int base = text_x(f, e), best = -1;
	size_t at = 0;
	for (size_t i = 0;; i = step(e, i, false)) {
		int d = abs(base + shown_width(f, e, i) - x);
		if (best < 0 || d < best) {
			best = d;
			at = i;
		}
		if (i >= e->len)
			break;
	}
	return at;
}

int ui_entry_pointer(struct ui_entry *e, const struct gui_pointer *p)
{
	if (p->type == GUI_BUTTON && p->button == BTN_LEFT) {
		if (p->down && inside(e->r, p->x, p->y)) {
			e->dragging = true;
			return move(e, offset_at(e, p->x), false) | UI_REDRAW;
		}
		e->dragging = false;
	} else if (p->type == GUI_MOTION && e->dragging) {
		return move(e, offset_at(e, p->x), true);
	}
	return 0;
}

void ui_entry_clear(struct ui_entry *e)
{
	explicit_bzero(e->text, sizeof(e->text));
	e->len = e->cursor = e->anchor = 0;
}

/* ---------------------------------------------------------- check boxes */

#define CHECK_SIZE      18

static struct draw_rect check_box(const struct ui_check *c)
{
	return (struct draw_rect){ c->r.x, c->r.y + (c->r.h - CHECK_SIZE) / 2, CHECK_SIZE,
				   CHECK_SIZE };
}

void ui_check_draw(struct draw *d, const struct ui_check *c)
{
	struct draw_rect b = check_box(c);
	if (c->focused)
		focus_ring(d, b, 4);
	if (c->checked) {
		draw_round_rect(d, b, 4, c->down ? UI_ACCENT_DARK : UI_ACCENT);
		/* the tick: down to the bottom, a third in, and up to the right */
		struct draw_path p;
		draw_path_init(&p);
		draw_move(&p, b.x + 4.5f, b.y + 9.5f);
		draw_line_to(&p, b.x + 7.5f, b.y + 12.5f);
		draw_line_to(&p, b.x + 13.5f, b.y + 5.5f);
		draw_stroke_path(d, &p, 2.2f, UI_ON_ACCENT);
		draw_path_free(&p);
	} else {
		draw_round_rect(d, b, 4, c->hot ? UI_ACCENT : UI_LINE);
		draw_round_rect(d, (struct draw_rect){ b.x + 1, b.y + 1, b.w - 2, b.h - 2 }, 3,
				c->down ? UI_RAISED : UI_SURFACE);
	}
	if (c->label)
		ui_label(d, ui_font(13), (struct draw_rect){ b.x + CHECK_SIZE + 8, c->r.y,
							     c->r.w - CHECK_SIZE - 8, c->r.h },
			 c->label, false, UI_TEXT);
}

int ui_check_pointer(struct ui_check *c, const struct gui_pointer *p)
{
	struct ui_button b = { .r = c->r, .hot = c->hot, .down = c->down };
	int r = ui_button_pointer(&b, p);       /* (a button, as far as the pointer goes) */
	c->hot = b.hot;
	c->down = b.down;
	if (r & UI_ACTIVATE) {
		c->checked = !c->checked;
		r = UI_REDRAW | UI_CHANGE;
	}
	return r;
}

int ui_check_key(struct ui_check *c, const struct gui_key *k)
{
	if (k->value != 1 || k->code != KEY_SPACE)
		return 0;
	c->checked = !c->checked;
	return UI_REDRAW | UI_CHANGE;
}

/* ---------------------------------------------------------- scrollbars */

#define THUMB_MIN       24

static bool scrolls(const struct ui_scroll *s)
{
	return s->total > s->shown && s->shown > 0;
}

/* The thumb: its top and height. */
static int thumb(const struct ui_scroll *s, int *h)
{
	*h = (int)((long)s->r.h * s->shown / s->total);
	if (*h < THUMB_MIN)
		*h = THUMB_MIN < s->r.h ? THUMB_MIN : s->r.h;
	return s->r.y + (int)((long)(s->r.h - *h) * s->pos / (s->total - s->shown));
}

void ui_scroll_draw(struct draw *d, const struct ui_scroll *s)
{
	if (!scrolls(s))
		return;
	int h, y = thumb(s, &h);
	draw_round_rect(d, s->r, s->r.w / 2.0f, 0x14ffffff);
	draw_round_rect(d, (struct draw_rect){ s->r.x + 1, y + 1, s->r.w - 2, h - 2 },
			(s->r.w - 2) / 2.0f, s->dragging ? UI_ACCENT : s->hot ? 0xffb4bccb : UI_DIM);
}

int ui_scroll_to(struct ui_scroll *s, int pos)
{
	int max = s->total > s->shown ? s->total - s->shown : 0;
	pos = pos < 0 ? 0 : pos > max ? max : pos;
	if (pos == s->pos)
		return 0;
	s->pos = pos;
	return UI_REDRAW | UI_CHANGE;
}

int ui_scroll_pointer(struct ui_scroll *s, const struct gui_pointer *p)
{
	if (!scrolls(s))
		return 0;
	int h, y = thumb(s, &h), r = 0;
	bool hot = s->hot, dragging = s->dragging;
	bool on_thumb = inside((struct draw_rect){ s->r.x, y, s->r.w, h }, p->x, p->y);
	switch (p->type) {
	case GUI_ENTER:
	case GUI_MOTION:
		s->hot = on_thumb;
		if (s->dragging && s->r.h > h)
			r |= ui_scroll_to(s, (int)((long)(p->y - s->grab - s->r.y) *
						   (s->total - s->shown) / (s->r.h - h)));
		break;
	case GUI_LEAVE:
		s->hot = false;
		break;
	case GUI_BUTTON:
		if (p->button != BTN_LEFT)
			break;
		if (!p->down) {
			s->dragging = false;
		} else if (on_thumb) {
			s->dragging = true;
			s->grab = p->y - y;
		} else if (inside(s->r, p->x, p->y)) {
			r |= ui_scroll_to(s, s->pos + (p->y < y ? -s->shown : s->shown));
		}
		break;
	}
	if (hot != s->hot || dragging != s->dragging)
		r |= UI_REDRAW;
	return r;
}

/* --------------------------------------------------------------- lists */

#define LIST_WHEEL      (3 * UI_ROW)    /* a turn of the wheel */
#define DOUBLE_CLICK    400000000ull    /* ns between a double click's presses, at most */

void ui_list_reset(struct ui_list *l)
{
	l->hot = -1;
	if (l->selected >= l->n)
		l->selected = l->n - 1;
	l->bar.r = (struct draw_rect){ l->r.x + l->r.w - UI_SCROLL_W - 3, l->r.y + 3, UI_SCROLL_W,
				       l->r.h - 6 };
	l->bar.total = l->n * UI_ROW;
	l->bar.shown = l->r.h - 2;
	ui_scroll_to(&l->bar, l->bar.pos);
}

void ui_list_draw(struct draw *d, const struct ui_list *l)
{
	const struct font *f = ui_font(14);
	draw_round_rect(d, l->r, RADIUS, l->focused ? UI_ACCENT : UI_LINE);
	struct draw_rect in = { l->r.x + 1, l->r.y + 1, l->r.w - 2, l->r.h - 2 };
	draw_round_rect(d, in, RADIUS - 1, UI_SURFACE);
	struct draw_rect old = draw_clip(d, in);
	int first = l->bar.pos / UI_ROW;
	for (int i = first; i < l->n && i * UI_ROW - l->bar.pos < in.h; i++) {
		struct draw_rect text = ui_list_row(l, i);
		struct draw_rect row = { in.x, text.y, text.w + 2 * PAD, UI_ROW };
		uint32_t fg = UI_TEXT;
		if (i == l->selected) {
			draw_round_rect(d, (struct draw_rect){ row.x + 3, row.y + 1, row.w - 6,
							       row.h - 2 }, 4,
					l->focused ? UI_ACCENT : UI_LINE);
			fg = l->focused ? UI_ON_ACCENT : UI_TEXT;
		} else if (i == l->hot) {
			draw_round_rect(d, (struct draw_rect){ row.x + 3, row.y + 1, row.w - 6,
							       row.h - 2 }, 4, UI_RAISED);
		}
		struct draw_rect inner = draw_clip(d, text);
		if (l->draw_item) {
			l->draw_item(d, l, i, text, fg);
			draw_unclip(d, inner);
			continue;
		}
		const char *item = l->items[i], *tab = l->tab ? strchr(item, '\t') : NULL;
		int y = baseline(f, row.y, row.h);
		draw_text_n(d, f, text.x, y, item, tab ? (size_t)(tab - item) : strlen(item), fg);
		if (tab)
			draw_text(d, f, text.x + l->tab, y, tab + 1, fg);
		draw_unclip(d, inner);
	}
	draw_unclip(d, old);
	ui_scroll_draw(d, &l->bar);
}

struct draw_rect ui_list_row(const struct ui_list *l, int i)
{
	int w = l->r.w - 2 - (scrolls(&l->bar) ? UI_SCROLL_W + 6 : 0);
	return (struct draw_rect){ l->r.x + 1 + PAD, l->r.y + 1 + i * UI_ROW - l->bar.pos,
				   w - 2 * PAD, UI_ROW };
}

int ui_list_select(struct ui_list *l, int i)
{
	if (l->n <= 0)
		return 0;
	i = i < 0 ? 0 : i >= l->n ? l->n - 1 : i;
	int r = 0;
	if (i * UI_ROW < l->bar.pos)
		r |= ui_scroll_to(&l->bar, i * UI_ROW);
	else if ((i + 1) * UI_ROW > l->bar.pos + l->bar.shown)
		r |= ui_scroll_to(&l->bar, (i + 1) * UI_ROW - l->bar.shown);
	if (i != l->selected) {
		l->selected = i;
		r |= UI_REDRAW | UI_CHANGE;
	}
	return r;
}

/* The row at y (in the window), or -1. */
static int row_at(const struct ui_list *l, int x, int y)
{
	if (!inside(l->r, x, y) || (scrolls(&l->bar) && x >= l->bar.r.x - 3))
		return -1;
	int i = (y - l->r.y - 1 + l->bar.pos) / UI_ROW;
	return i < l->n ? i : -1;
}

int ui_list_pointer(struct ui_list *l, const struct gui_pointer *p)
{
	int r = 0, hot = l->hot;
	if (l->bar.dragging || (scrolls(&l->bar) && inside(l->bar.r, p->x, p->y)) ||
	    l->bar.hot) {
		r = ui_scroll_pointer(&l->bar, p) & ~UI_CHANGE;  /* (the list's value is the same) */
		l->hot = -1;
	} else if (p->type == GUI_SCROLL) {
		r = ui_scroll_to(&l->bar, l->bar.pos - p->scroll * LIST_WHEEL) & ~UI_CHANGE;
		l->hot = row_at(l, p->x, p->y);         /* (another row is under it now) */
	} else {
		l->hot = p->type == GUI_LEAVE ? -1 : row_at(l, p->x, p->y);
		if (p->type == GUI_BUTTON && p->down && p->button == BTN_LEFT && l->hot >= 0) {
			uint64_t now = sys_clock();
			r |= ui_list_select(l, l->hot);
			if (l->hot == l->clicked && now - l->clicked_at < DOUBLE_CLICK) {
				r |= UI_ACTIVATE;
				now = 0;                /* (a third press starts again) */
			}
			l->clicked = l->hot;
			l->clicked_at = now;
		}
	}
	if (hot != l->hot)
		r |= UI_REDRAW;
	return r;
}

int ui_list_key(struct ui_list *l, const struct gui_key *k)
{
	if (!k->value)
		return 0;
	int page = l->bar.shown / UI_ROW > 1 ? l->bar.shown / UI_ROW - 1 : 1;
	int sel = l->selected;
	switch (k->code) {
	case KEY_UP: return ui_list_select(l, sel < 0 ? 0 : sel - 1);
	case KEY_DOWN: return ui_list_select(l, sel + 1);
	case KEY_PAGEUP: return ui_list_select(l, sel - page);
	case KEY_PAGEDOWN: return ui_list_select(l, sel + page);
	case KEY_HOME: return ui_list_select(l, 0);
	case KEY_END: return ui_list_select(l, l->n - 1);
	case KEY_ENTER:
	case KEY_KPENTER: return sel >= 0 && k->value == 1 ? UI_ACTIVATE : 0;
	}
	return 0;
}

/* --------------------------------------------------------------- focus */

void ui_focus_add(struct ui_focus *f, bool *focused)
{
	if (f->n < UI_FOCUS_MAX)
		f->flags[f->n++] = focused;
}

void ui_focus_set(struct ui_focus *f, bool *focused)
{
	for (int i = 0; i < f->n; i++)
		*f->flags[i] = f->flags[i] == focused;
}

int ui_focus_key(struct ui_focus *f, const struct gui_key *k)
{
	if (!k->value || k->code != KEY_TAB || !f->n)
		return 0;
	int cur = -1;
	for (int i = 0; i < f->n; i++)
		if (*f->flags[i])
			cur = i;
	int next = k->mods & KBD_SHIFT ? (cur <= 0 ? f->n - 1 : cur - 1) : (cur + 1) % f->n;
	ui_focus_set(f, f->flags[next]);
	return UI_REDRAW;
}

/* --------------------------------------------------------------- menus */

/* The top of item i, and its height. */
static int item_y(const struct ui_menu *m, int i, int *h)
{
	int y = MENU_PAD;
	for (int j = 0; j < i; j++)
		y += m->items[j] ? MENU_ROW : MENU_LINE;
	*h = m->items[i] ? MENU_ROW : MENU_LINE;
	return y;
}

void ui_menu_size(struct ui_menu *m, int *width, int *height)
{
	int w = 120, h;
	for (int i = 0; i < m->n; i++) {
		int tw = m->items[i] ? text_width(ui_font(MENU_SIZE), m->items[i]) + 4 * PAD : 0;
		w = tw > w ? tw : w;
	}
	m->w = *width = w;
	m->h = *height = m->n ? item_y(m, m->n - 1, &h) + h + MENU_PAD : 2 * MENU_PAD;
}

void ui_menu_draw(struct draw *d, const struct ui_menu *m, int width, int height)
{
	draw_clear(d, (struct draw_rect){ 0, 0, width, height });   /* (round corners) */
	draw_round_rect(d, (struct draw_rect){ 0, 0, width, height }, RADIUS, UI_LINE);
	draw_round_rect(d, (struct draw_rect){ 1, 1, width - 2, height - 2 }, RADIUS - 1,
			UI_BG);
	for (int i = 0; i < m->n; i++) {
		int h, y = item_y(m, i, &h);
		if (!m->items[i]) {
			draw_fill(d, (struct draw_rect){ PAD, y + h / 2, width - 2 * PAD, 1 },
				  UI_LINE);
			continue;
		}
		if (i == m->hot)
			draw_round_rect(d, (struct draw_rect){ MENU_PAD, y, width - 2 * MENU_PAD, h },
					4, UI_ACCENT);
		ui_label(d, ui_font(MENU_SIZE), (struct draw_rect){ 2 * PAD, y, width, h },
			 m->items[i], false, i == m->hot ? UI_ON_ACCENT : UI_TEXT);
	}
}

/* The item at y, or -1. */
static int item_at(const struct ui_menu *m, int x, int y)
{
	if (x < 0 || x >= m->w)
		return -1;
	for (int i = 0; i < m->n; i++) {
		int h, top = item_y(m, i, &h);
		if (y >= top && y < top + h)
			return m->items[i] ? i : -1;
	}
	return -1;
}

int ui_menu_pointer(struct ui_menu *m, const struct gui_pointer *p, int *chosen)
{
	int hot = m->hot, r = 0;
	if (p->type == GUI_LEAVE)
		m->hot = -1;
	else if (p->type != GUI_SCROLL)
		m->hot = item_at(m, p->x, p->y);
	if (p->type == GUI_BUTTON && !p->down && m->hot >= 0) {
		*chosen = m->hot;
		r |= UI_ACTIVATE;
	}
	if (hot != m->hot)
		r |= UI_REDRAW;
	return r;
}
