/*
 * Text: UTF-8, fonts, and drawing characters (see <inix/draw.h>).
 *
 * The built-in font is the console's, Spleen 8 x 16 (Latin-1), made
 * bigger by whole numbers; characters it lacks are drawn as '?'.
 * TrueType fonts are in truetype.c.
 */
#include <string.h>
#include "../../sys/dev/wsfont/wsfont.h"
#include "draw_impl.h"

#define MAX_SCALE       4

uint32_t utf8_next(const char **sp, const char *end)
{
	const unsigned char *s = (const unsigned char *)*sp, *e = (const unsigned char *)end;
	uint32_t c = *s++;
	int n = c >= 0xf0 && c < 0xf8 ? 3 : c >= 0xe0 ? 2 : c >= 0xc2 ? 1 : 0;
	if (c >= 0x80 && n == 0) {
		c = 0xfffd;             /* a stray continuation byte, or 0xc0, 0xc1 */
	} else if (n) {
		uint32_t v = c & (0x3f >> n);
		int i = 0;
		for (; i < n && (!e || s + i < e) && (s[i] & 0xc0) == 0x80; i++)
			v = v << 6 | (s[i] & 0x3f);
		if (i < n || v > 0x10ffff || (v >= 0xd800 && v < 0xe000) ||
		    v < (n == 1 ? 0x80u : n == 2 ? 0x800u : 0x10000u)) {
			c = 0xfffd;     /* cut short, or not as it should be */
		} else {
			c = v;
			s += n;
		}
	}
	*sp = (const char *)s;
	return c;
}

static bool builtin_glyph(const struct font *f, uint32_t ch, struct glyph *g)
{
	static uint8_t alpha[FONT_WIDTH * MAX_SCALE * FONT_HEIGHT * MAX_SCALE];
	int k = f->scale;
	const unsigned char *bits = spleen8x16[ch < 256 ? ch : '?'];
	for (int y = 0; y < FONT_HEIGHT * k; y++)
		for (int x = 0; x < FONT_WIDTH * k; x++)
			alpha[y * FONT_WIDTH * k + x] = bits[y / k] & (0x80 >> (x / k)) ? 255 : 0;
	*g = (struct glyph){ FONT_WIDTH * k, FONT_HEIGHT * k, 0, -f->ascent, FONT_WIDTH * k,
			     alpha };
	return true;
}

const struct font *font_builtin(int scale)
{
	static struct font fonts[MAX_SCALE];
	scale = scale < 1 ? 1 : scale > MAX_SCALE ? MAX_SCALE : scale;
	struct font *f = &fonts[scale - 1];
	if (!f->glyph)
		*f = (struct font){ .height = FONT_HEIGHT * scale, .ascent = 12 * scale,
				    .glyph = builtin_glyph, .scale = scale };
	return f;
}

void blend_mask(struct draw *d, int x, int y, int w, int h, const uint8_t *alpha,
		uint32_t color)
{
	struct draw_rect r = rect_and((struct draw_rect){ x, y, w, h }, d->clip);
	for (int j = r.y; j < r.y + r.h; j++) {
		const uint8_t *a = alpha + (size_t)(j - y) * w + (r.x - x);
		uint32_t *px = d->pm->px + (size_t)j * d->pm->stride + r.x;
		for (int i = 0; i < r.w; i++)
			if (a[i])
				px[i] = over(px[i], premul(color, a[i]));
	}
}

int draw_text_n(struct draw *d, const struct font *f, int x, int y, const char *s,
		size_t len, uint32_t color)
{
	const char *end = s + len;
	struct glyph g;
	uint32_t prev = 0;
	while (s < end) {
		uint32_t ch = utf8_next(&s, end);
		if (!f->glyph(f, ch, &g))
			continue;
		if (prev && f->kern)
			x += f->kern(f, prev, ch);
		prev = ch;
		blend_mask(d, x + g.left + d->ox, y + g.top + d->oy, g.w, g.h, g.alpha, color);
		x += g.advance;
	}
	return x;
}

int draw_text(struct draw *d, const struct font *f, int x, int y, const char *s,
	      uint32_t color)
{
	return draw_text_n(d, f, x, y, s, strlen(s), color);
}

int text_width_n(const struct font *f, const char *s, size_t len)
{
	const char *end = s + len;
	struct glyph g;
	int w = 0;
	uint32_t prev = 0;
	while (s < end) {
		uint32_t ch = utf8_next(&s, end);
		if (!f->glyph(f, ch, &g))
			continue;
		if (prev && f->kern)
			w += f->kern(f, prev, ch);
		prev = ch;
		w += g.advance;
	}
	return w;
}

int text_width(const struct font *f, const char *s)
{
	return text_width_n(f, s, strlen(s));
}
