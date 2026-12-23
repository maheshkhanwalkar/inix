/* Rectangles, gradients and pixmaps (see <inix/draw.h>). */
#include <inix/draw.h>
#include "draw_impl.h"

void draw_init(struct draw *d, struct pixmap *pm)
{
	*d = (struct draw){ pm, { 0, 0, pm->w, pm->h }, 0, 0 };
}

struct draw_rect draw_clip(struct draw *d, struct draw_rect r)
{
	struct draw_rect old = d->clip;
	r.x += d->ox;
	r.y += d->oy;
	d->clip = rect_and(d->clip, r);
	return old;
}

void draw_unclip(struct draw *d, struct draw_rect old)
{
	d->clip = old;
}

/* r (from the origin) on the pixmap, within the clip. */
static struct draw_rect place(const struct draw *d, struct draw_rect r)
{
	r.x += d->ox;
	r.y += d->oy;
	return rect_and(r, d->clip);
}

static void fill_premul(struct draw *d, struct draw_rect r, uint32_t p)
{
	r = place(d, r);
	for (int y = r.y; y < r.y + r.h; y++) {
		uint32_t *row = d->pm->px + (size_t)y * d->pm->stride + r.x;
		if (p >> 24 == 255)
			for (int x = 0; x < r.w; x++)
				row[x] = p;
		else
			for (int x = 0; x < r.w; x++)
				row[x] = over(row[x], p);
	}
}

void draw_fill(struct draw *d, struct draw_rect r, uint32_t color)
{
	if (color >> 24)
		fill_premul(d, r, premul(color, 255));
}

void draw_box(struct draw *d, struct draw_rect r, int width, uint32_t color)
{
	if (width * 2 >= r.w || width * 2 >= r.h) {
		draw_fill(d, r, color);
		return;
	}
	draw_fill(d, (struct draw_rect){ r.x, r.y, r.w, width }, color);
	draw_fill(d, (struct draw_rect){ r.x, r.y + r.h - width, r.w, width }, color);
	draw_fill(d, (struct draw_rect){ r.x, r.y + width, width, r.h - 2 * width }, color);
	draw_fill(d, (struct draw_rect){ r.x + r.w - width, r.y + width, width,
					 r.h - 2 * width }, color);
}

/* Each channel (alpha too) of a, b mixed: t of 256 parts b. */
static uint32_t mix(uint32_t a, uint32_t b, unsigned t)
{
	uint32_t r = 0;
	for (int s = 0; s < 32; s += 8) {
		unsigned ca = a >> s & 0xff, cb = b >> s & 0xff;
		r |= (uint32_t)((ca * (256 - t) + cb * t) >> 8) << s;
	}
	return r;
}

void draw_gradient(struct draw *d, struct draw_rect r, uint32_t top, uint32_t bottom)
{
	for (int y = 0; y < r.h; y++) {
		unsigned t = r.h > 1 ? (unsigned)(y * 256 / (r.h - 1)) : 0;
		draw_fill(d, (struct draw_rect){ r.x, r.y + y, r.w, 1 },
			  mix(top, bottom, t > 256 ? 256 : t));
	}
}

/* Where src's part 'from' lands at x, y, clipped; *sx, *sy: its first pixel in src. */
static struct draw_rect blit_area(const struct draw *d, int x, int y, const struct pixmap *src,
				  struct draw_rect from, int *sx, int *sy)
{
	from = rect_and(from, (struct draw_rect){ 0, 0, src->w, src->h });
	struct draw_rect r = place(d, (struct draw_rect){ x, y, from.w, from.h });
	*sx = from.x + (r.x - (x + d->ox));
	*sy = from.y + (r.y - (y + d->oy));
	return r;
}

void draw_copy(struct draw *d, int x, int y, const struct pixmap *src, struct draw_rect from)
{
	int sx, sy;
	struct draw_rect r = blit_area(d, x, y, src, from, &sx, &sy);
	for (int j = 0; j < r.h; j++) {
		const uint32_t *s = src->px + (size_t)(sy + j) * src->stride + sx;
		uint32_t *t = d->pm->px + (size_t)(r.y + j) * d->pm->stride + r.x;
		for (int i = 0; i < r.w; i++)
			t[i] = s[i];
	}
}

void draw_over(struct draw *d, int x, int y, const struct pixmap *src, struct draw_rect from)
{
	int sx, sy;
	struct draw_rect r = blit_area(d, x, y, src, from, &sx, &sy);
	for (int j = 0; j < r.h; j++) {
		const uint32_t *s = src->px + (size_t)(sy + j) * src->stride + sx;
		uint32_t *t = d->pm->px + (size_t)(r.y + j) * d->pm->stride + r.x;
		for (int i = 0; i < r.w; i++)
			t[i] = over(t[i], s[i]);
	}
}
