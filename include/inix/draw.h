/*
 * libdraw: drawing into memory, for windows (libgui) and images.
 *
 * A pixmap is 32-bit pixels, 0xAARRGGBB with the alpha premultiplied
 * (as the display takes them).  Drawing goes through a struct draw: the
 * pixmap, a clip rectangle that nothing is drawn outside, and an origin
 * that coordinates are from.  Colors are given as 0xAARRGGBB with the
 * alpha *not* premultiplied (0xff...: opaque), the usual way to write
 * them; draw_rgb() makes an opaque one.
 *
 * Shapes are anti-aliased: a path (lines and Bezier curves, in pixels as
 * floats) is filled by working out how much of each pixel it covers.
 * Rectangles on whole pixels are filled directly.  Text is drawn with a
 * struct font, which gives each character's picture as coverage: the
 * built-in bitmap font (Latin-1), at any whole scale; outline fonts can
 * come through the same interface.
 */
#ifndef _INIX_DRAW_H_
#define _INIX_DRAW_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct pixmap {
	uint32_t *px;
	int w, h;
	int stride;                     /* pixels a row */
};

struct draw_rect {
	int x, y, w, h;
};

struct draw {
	struct pixmap *pm;
	struct draw_rect clip;          /* in the pixmap */
	int ox, oy;                     /* the origin, in the pixmap */
};

static inline uint32_t draw_rgb(uint32_t rgb)
{
	return 0xff000000 | rgb;
}

/* Draw on all of pm, from its top left. */
void draw_init(struct draw *d, struct pixmap *pm);
/* Draw within r only (from the origin), as well as within what was allowed. */
struct draw_rect draw_clip(struct draw *d, struct draw_rect r);  /* returns the old clip */
void draw_unclip(struct draw *d, struct draw_rect old);

/* Rectangles, lines. */
void draw_fill(struct draw *d, struct draw_rect r, uint32_t color);
void draw_clear(struct draw *d, struct draw_rect r);    /* to transparent */
void draw_box(struct draw *d, struct draw_rect r, int width, uint32_t color);  /* outline */
void draw_gradient(struct draw *d, struct draw_rect r, uint32_t top, uint32_t bottom);
/*
 * A soft shadow round r (a rectangle with corners of radius), fading
 * out over blur pixels from color; only outside r, which is for what
 * casts it to cover.
 */
void draw_shadow(struct draw *d, struct draw_rect r, float radius, int blur, uint32_t color);
void draw_line(struct draw *d, float x0, float y0, float x1, float y1, float width,
	       uint32_t color);

/* Pixmaps: copied as they are, or over what is there (by their alpha). */
void draw_copy(struct draw *d, int x, int y, const struct pixmap *src, struct draw_rect from);
void draw_over(struct draw *d, int x, int y, const struct pixmap *src, struct draw_rect from);

/* Paths: lines and curves, filled or stroked (anti-aliased). */
struct draw_path {
	float *seg;                     /* lines, 4 floats each (curves made lines) */
	size_t n, max;
	float x, y;                     /* where the pen is */
	float x0, y0;                   /* where this part began */
	bool failed;                    /* out of memory: drawing does nothing */
};

void draw_path_init(struct draw_path *p);
void draw_path_free(struct draw_path *p);
void draw_path_reset(struct draw_path *p);
void draw_move(struct draw_path *p, float x, float y);
void draw_line_to(struct draw_path *p, float x, float y);
void draw_quad_to(struct draw_path *p, float cx, float cy, float x, float y);
void draw_cubic_to(struct draw_path *p, float c1x, float c1y, float c2x, float c2y,
		   float x, float y);
void draw_close(struct draw_path *p);
void draw_path_rect(struct draw_path *p, float x, float y, float w, float h, float radius);
void draw_path_ellipse(struct draw_path *p, float cx, float cy, float rx, float ry);

/*
 * Fill: where the path goes round once or more (a part drawn the other
 * way round inside another is a hole).  Stroke: a line of that width
 * along it, with round joins and ends.
 */
void draw_fill_path(struct draw *d, const struct draw_path *p, uint32_t color);
void draw_stroke_path(struct draw *d, const struct draw_path *p, float width, uint32_t color);

/* Shorthands. */
void draw_round_rect(struct draw *d, struct draw_rect r, float radius, uint32_t color);
void draw_circle(struct draw *d, float cx, float cy, float radius, uint32_t color);

/* Fonts and text. */
struct glyph {
	int w, h;                       /* the picture's size */
	int left, top;                  /* its top left, from the pen on the baseline */
	int advance;                    /* how far the pen goes */
	const uint8_t *alpha;           /* w * h coverages, 0 to 255 (stride: w) */
};

struct font {
	int height;                     /* a line, in pixels */
	int ascent;                     /* the baseline below a line's top */
	/* Character ch's glyph, good until the next call; false: none. */
	bool (*glyph)(const struct font *f, uint32_t ch, struct glyph *g);
	/* How much nearer b goes after a (pixels, negative), or NULL. */
	int (*kern)(const struct font *f, uint32_t a, uint32_t b);
	void *data;
	int scale;
};

/* The built-in 8 x 16 font, made 'scale' times bigger (1 to 4). */
const struct font *font_builtin(int scale);

/*
 * TrueType fonts.  A face is a font file, read once; a font is a face
 * at a size (px: the em, in pixels), drawn anti-aliased, unhinted.
 * face_open takes a path, or the name of a file in /share/fonts
 * ("DejaVuSans"); face_load takes a file in memory, which must last as
 * long as the face does, as the face must its fonts.
 */
struct face;
struct face *face_open(const char *path);
struct face *face_load(const void *data, size_t size);
void face_close(struct face *face);
struct font *font_new(struct face *face, float px);
void font_free(struct font *f);

/*
 * The system's fonts, by name: "sans", "sans-bold", "mono" or
 * "mono-bold" (DejaVu), or a file's in /share/fonts.  Each is kept once
 * made, and is never freed; the built-in font stands in for one that
 * cannot be had.
 */
const struct font *font_named(const char *name, float px);

/* Draw UTF-8 text with its baseline at y; returns where the pen ends (x). */
int draw_text(struct draw *d, const struct font *f, int x, int y, const char *s,
	      uint32_t color);
int draw_text_n(struct draw *d, const struct font *f, int x, int y, const char *s,
		size_t len, uint32_t color);
/* How wide text is, in pixels. */
int text_width(const struct font *f, const char *s);
int text_width_n(const struct font *f, const char *s, size_t len);

/* The next character of UTF-8 text (bad bytes are U+FFFD, one each). */
uint32_t utf8_next(const char **s, const char *end);

#endif
