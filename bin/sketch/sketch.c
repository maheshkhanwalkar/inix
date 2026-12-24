/*
 * sketch: drawing with the mouse.
 *
 * The left button draws; the right one opens a menu of colours (and
 * Clear); c clears, too, and q (or closing the window) ends it.  What
 * is drawn is kept in a canvas of its own, which the window shows: a
 * stroke changes the canvas, and the window draws again only the part
 * the stroke changed.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inix/gui.h>
#include <inix/input.h>

#define PAPER   0xffffffff
#define ITEM_H  24
#define MENU_W  120
#define PEN     3.0f

static const struct { const char *name; uint32_t color; } items[] = {
	{ "Black", 0xff2e3440 }, { "Red", 0xffbf616a }, { "Green", 0xffa3be8c },
	{ "Blue", 0xff5e81ac }, { "Clear", 0 },
};
#define NITEMS  (int)(sizeof(items) / sizeof(items[0]))

static struct pixmap canvas;
static uint32_t pen = 0xff2e3440;
static bool drawing;
static float last_x, last_y;
static struct gui_window *window, *menu;
static int chosen = -1;                 /* the menu item under the pointer */

/* The canvas, grown (or made) to w x h, keeping what is on it. */
static void canvas_size(int w, int h)
{
	if (w <= canvas.w && h <= canvas.h)
		return;
	w = w > canvas.w ? w : canvas.w;
	h = h > canvas.h ? h : canvas.h;
	uint32_t *px = malloc((size_t)w * h * 4);
	if (!px)
		return;
	for (int i = 0; i < w * h; i++)
		px[i] = PAPER;
	for (int y = 0; y < canvas.h; y++)
		memcpy(px + (size_t)y * w, canvas.px + (size_t)y * canvas.stride, canvas.w * 4);
	free(canvas.px);
	canvas = (struct pixmap){ px, w, h, w };
}

static void clear(void)
{
	for (int i = 0; i < canvas.w * canvas.h; i++)
		canvas.px[i] = PAPER;
	gui_redraw(window);
}

static void stroke(float x, float y)
{
	struct draw d;
	draw_init(&d, &canvas);
	draw_line(&d, last_x, last_y, x, y, PEN, pen);
	float x0 = last_x < x ? last_x : x, y0 = last_y < y ? last_y : y;
	float x1 = last_x < x ? x : last_x, y1 = last_y < y ? y : last_y;
	gui_damage(window, (struct draw_rect){ (int)x0 - 3, (int)y0 - 3, (int)(x1 - x0) + 7,
					       (int)(y1 - y0) + 7 });
	last_x = x;
	last_y = y;
}

/* ------------------------------------------------------------- the menu */

static void menu_draw(struct gui_window *w, struct draw *d, void *arg)
{
	(void)w, (void)arg;
	const struct font *f = font_named("sans", 13);
	draw_fill(d, (struct draw_rect){ 0, 0, MENU_W, NITEMS * ITEM_H }, draw_rgb(0x4c566a));
	for (int i = 0; i < NITEMS; i++) {
		struct draw_rect r = { 1, i * ITEM_H + (i == 0), MENU_W - 2, ITEM_H - 1 - (i == 0) };
		draw_fill(d, r, draw_rgb(i == chosen ? 0x88c0d0 : 0xeceff4));
		if (items[i].color)
			draw_round_rect(d, (struct draw_rect){ 8, i * ITEM_H + 6, 12, 12 }, 3,
					items[i].color);
		draw_text(d, f, 28, i * ITEM_H + 17, items[i].name, draw_rgb(0x2e3440));
	}
}

static void menu_close(struct gui_window *w, void *arg)
{
	(void)arg;
	gui_window_destroy(w);
	menu = NULL;
}

static void menu_pointer(struct gui_window *w, const struct gui_pointer *p, void *arg)
{
	int item = p->type == GUI_LEAVE || p->y < 0 ? -1 : p->y / ITEM_H;
	if (item >= NITEMS)
		item = -1;
	if (item != chosen) {
		chosen = item;
		gui_redraw(w);
	}
	if (p->type == GUI_BUTTON && !p->down && item >= 0) {
		if (items[item].color)
			pen = items[item].color;
		else
			clear();
		menu_close(w, arg);
	}
}

/* ----------------------------------------------------------- the window */

static void draw(struct gui_window *w, struct draw *d, void *arg)
{
	(void)w, (void)arg;
	draw_copy(d, 0, 0, &canvas, (struct draw_rect){ 0, 0, canvas.w, canvas.h });
}

static void resized(struct gui_window *w, int width, int height, void *arg)
{
	(void)w, (void)arg;
	canvas_size(width, height);
}

static void pointer(struct gui_window *w, const struct gui_pointer *p, void *arg)
{
	static const struct gui_handlers menu_handlers = {
		.draw = menu_draw, .pointer = menu_pointer, .close = menu_close,
	};
	(void)arg;
	if (p->type == GUI_BUTTON && p->button == BTN_LEFT) {
		drawing = p->down;
		last_x = p->x;
		last_y = p->y;
		if (p->down)
			stroke(p->x + 0.01f, p->y);     /* a dot */
	} else if (p->type == GUI_MOTION && drawing) {
		stroke(p->x, p->y);
	} else if (p->type == GUI_BUTTON && p->button == BTN_RIGHT && p->down && !menu) {
		chosen = -1;
		menu = gui_popup(w, p->x, p->y, MENU_W, NITEMS * ITEM_H, &menu_handlers, NULL);
	}
}

static void key(struct gui_window *w, const struct gui_key *k, void *arg)
{
	(void)w, (void)arg;
	if (k->value && strcmp(k->text, "c") == 0)
		clear();
	else if (k->value && strcmp(k->text, "q") == 0)
		gui_quit(gui_of(w));
}

int main(void)
{
	static const struct gui_handlers handlers = {
		.draw = draw, .resized = resized, .pointer = pointer, .key = key,
	};
	struct gui *g = gui_open();
	if (!g) {
		perror("sketch: the display");
		return 1;
	}
	canvas_size(480, 360);
	window = gui_window(g, "sketch", 480, 360, &handlers, NULL);
	if (!window || !canvas.px)
		return 1;
	gui_set_opaque(window, true);
	return gui_run(g) < 0;
}
