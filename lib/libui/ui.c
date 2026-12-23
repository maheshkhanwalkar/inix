/*
 * libui: buttons, entries and menus (see <inix/ui.h>).
 */
#include <string.h>
#include <inix/input.h>
#include <inix/kbd.h>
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

/* ------------------------------------------------------------- buttons */

void ui_button_draw(struct draw *d, const struct ui_button *b)
{
	uint32_t bg, fg = b->primary ? UI_ON_ACCENT : UI_TEXT;
	if (b->primary)
		bg = b->down ? UI_ACCENT_DARK : b->hot ? 0xff9fd0de : UI_ACCENT;
	else
		bg = b->down ? UI_SURFACE : b->hot ? UI_RAISED : UI_SURFACE;
	if (!b->primary)
		draw_round_rect(d, b->r, RADIUS, UI_LINE);
	struct draw_rect in = b->primary ? b->r : (struct draw_rect){ b->r.x + 1, b->r.y + 1,
								      b->r.w - 2, b->r.h - 2 };
	draw_round_rect(d, in, RADIUS - 1, bg);
	ui_label(d, ui_bold(13), b->r, b->label, true, fg);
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

void ui_entry_draw(struct draw *d, const struct ui_entry *e)
{
	const struct font *f = ui_font(14);
	draw_round_rect(d, e->r, RADIUS, e->focused ? UI_ACCENT : UI_LINE);
	struct draw_rect in = { e->r.x + (e->focused ? 2 : 1), e->r.y + (e->focused ? 2 : 1),
				e->r.w - (e->focused ? 4 : 2), e->r.h - (e->focused ? 4 : 2) };
	draw_round_rect(d, in, RADIUS - 1, UI_SURFACE);

	struct draw_rect old = draw_clip(d, (struct draw_rect){ e->r.x + PAD / 2, e->r.y,
								e->r.w - PAD, e->r.h });
	int y = baseline(f, e->r.y, e->r.h), x = e->r.x + PAD;
	/* Scrolled, if need be, so that the cursor shows. */
	int cx = shown_width(f, e, e->cursor), room = e->r.w - 2 * PAD;
	if (cx > room)
		x -= cx - room;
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
		draw_fill(d, (struct draw_rect){ x + cx, y - f->ascent + 2, 2, f->height - 3 },
			  UI_ACCENT);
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

/* Take out bytes [from, to). */
static void cut(struct ui_entry *e, size_t from, size_t to)
{
	memmove(e->text + from, e->text + to, e->len - to);
	e->len -= to - from;
	memset(e->text + e->len, 0, to - from);
	e->cursor = from;
}

int ui_entry_key(struct ui_entry *e, const struct gui_key *k)
{
	if (!k->value)
		return 0;
	size_t old = e->cursor;
	switch (k->code) {
	case KEY_ENTER:
	case KEY_KPENTER:
		return UI_ACTIVATE;
	case KEY_BACKSPACE:
		if (!e->cursor)
			return 0;
		cut(e, step(e, e->cursor, true), e->cursor);
		return UI_REDRAW;
	case KEY_DELETE:
		if (e->cursor == e->len)
			return 0;
		cut(e, e->cursor, step(e, e->cursor, false));
		return UI_REDRAW;
	case KEY_LEFT:
		e->cursor = step(e, e->cursor, true);
		break;
	case KEY_RIGHT:
		e->cursor = step(e, e->cursor, false);
		break;
	case KEY_HOME:
		e->cursor = 0;
		break;
	case KEY_END:
		e->cursor = e->len;
		break;
	default:
		if ((k->mods & KBD_CTRL) && k->code == KEY_A + ('u' - 'a')) {
			ui_entry_clear(e);
			return UI_REDRAW;
		}
		size_t n = strlen(k->text);
		if (!n || (unsigned char)k->text[0] < 0x20 || k->text[0] == 0x7f ||
		    e->len + n >= UI_ENTRY_MAX)
			return 0;
		memmove(e->text + e->cursor + n, e->text + e->cursor, e->len - e->cursor);
		memcpy(e->text + e->cursor, k->text, n);
		e->len += n;
		e->cursor += n;
		return UI_REDRAW;
	}
	return e->cursor != old ? UI_REDRAW : 0;
}

void ui_entry_clear(struct ui_entry *e)
{
	explicit_bzero(e->text, sizeof(e->text));
	e->len = e->cursor = 0;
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
