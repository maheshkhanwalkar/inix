/* libdraw's insides: pixels and rectangles. */
#ifndef _LIBDRAW_DRAW_IMPL_H_
#define _LIBDRAW_DRAW_IMPL_H_

#include <inix/draw.h>

/* x * a / 255, rounded, for a, x in 0..255. */
static inline unsigned mul255(unsigned x, unsigned a)
{
	unsigned t = x * a + 128;
	return (t + (t >> 8)) >> 8;
}

/* A color (alpha not premultiplied) at coverage cov (0..255), premultiplied. */
static inline uint32_t premul(uint32_t color, unsigned cov)
{
	unsigned a = mul255(color >> 24, cov);
	return a << 24 | mul255(color >> 16 & 0xff, a) << 16 | mul255(color >> 8 & 0xff, a) << 8 |
	       mul255(color & 0xff, a);
}

/* Premultiplied p over q. */
static inline uint32_t over(uint32_t q, uint32_t p)
{
	unsigned k = 255 - (p >> 24);
	if (k == 0)
		return p;
	return p + (mul255(q >> 24, k) << 24) + (mul255(q >> 16 & 0xff, k) << 16) +
	       (mul255(q >> 8 & 0xff, k) << 8) + mul255(q & 0xff, k);
}

static inline struct draw_rect rect_and(struct draw_rect a, struct draw_rect b)
{
	int x0 = a.x > b.x ? a.x : b.x, y0 = a.y > b.y ? a.y : b.y;
	int x1 = a.x + a.w < b.x + b.w ? a.x + a.w : b.x + b.w;
	int y1 = a.y + a.h < b.y + b.h ? a.y + a.h : b.y + b.h;
	return x1 > x0 && y1 > y0 ? (struct draw_rect){ x0, y0, x1 - x0, y1 - y0 }
				  : (struct draw_rect){ 0, 0, 0, 0 };
}

/*
 * The coverage of path p, moved by ox, oy, in a mask of w x h (stride
 * w) at 0, 0; false if out of memory.
 */
bool path_mask(const struct draw_path *p, float ox, float oy, int w, int h, uint8_t *mask);

/* Blend a coverage mask (w x h, stride w) in color at x, y (on the pixmap, unclipped). */
void blend_mask(struct draw *d, int x, int y, int w, int h, const uint8_t *alpha,
		uint32_t color);

#endif
