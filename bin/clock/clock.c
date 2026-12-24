/*
 * clock: a clock in a window (UTC, there being no time zones yet).
 *
 * Drawn anew every second, at whatever size the window is.
 */
#include <math.h>
#include <stdio.h>
#include <time.h>
#include <inix/gui.h>

#define FACE    0xffeceff4
#define RIM     0xff4c566a
#define HANDS   0xff2e3440
#define SECONDS 0xffbf616a

/* A hand from the middle, a fraction 'turn' of the way round, of length r. */
static void hand(struct draw *d, float cx, float cy, float turn, float r, float width,
		 uint32_t color)
{
	float a = turn * 2 * (float)M_PI;
	draw_line(d, cx - sinf(a) * r * 0.15f, cy + cosf(a) * r * 0.15f, cx + sinf(a) * r,
		  cy - cosf(a) * r, width, color);
}

static void draw(struct gui_window *w, struct draw *d, void *arg)
{
	(void)arg;
	int width, height;
	gui_size(w, &width, &height);
	float cx = width / 2.0f, cy = height / 2.0f;
	float r = (width < height ? width : height) / 2.0f - 6;

	draw_fill(d, (struct draw_rect){ 0, 0, width, height }, draw_rgb(0xd8dee9));
	draw_circle(d, cx, cy, r + 3, RIM);
	draw_circle(d, cx, cy, r, FACE);
	for (int i = 0; i < 60; i++) {
		float a = i * (float)M_PI / 30, in = i % 5 ? 0.92f : 0.82f;
		draw_line(d, cx + sinf(a) * r * in, cy - cosf(a) * r * in, cx + sinf(a) * r * 0.97f,
			  cy - cosf(a) * r * 0.97f, i % 5 ? r / 90 : r / 40, HANDS);
	}

	time_t t = time(NULL);
	struct tm tm;
	gmtime_r(&t, &tm);
	float s = tm.tm_sec, m = tm.tm_min + s / 60, h = tm.tm_hour % 12 + m / 60;
	hand(d, cx, cy, h / 12, r * 0.5f, r / 14, HANDS);
	hand(d, cx, cy, m / 60, r * 0.78f, r / 20, HANDS);
	hand(d, cx, cy, s / 60, r * 0.85f, r / 60 + 1, SECONDS);
	draw_circle(d, cx, cy, r / 25 + 2, SECONDS);
}

static void tick(void *arg)
{
	gui_redraw(arg);
}

int main(void)
{
	static const struct gui_handlers handlers = { .draw = draw };
	struct gui *g = gui_open();
	if (!g) {
		perror("clock: the display");
		return 1;
	}
	struct gui_window *w = gui_window(g, "clock", 240, 240, &handlers, NULL);
	if (!w)
		return 1;
	gui_set_opaque(w, true);
	gui_set_min_size(w, 64, 64);
	gui_every_second(g, tick, w);
	return gui_run(g) < 0;
}
