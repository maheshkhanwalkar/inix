/*
 * TrueType fonts (see <inix/draw.h>).
 *
 * What is read: the character map (cmap formats 4 and 12), the outlines
 * (glyf, simple and composite), advances (hmtx), the line's metrics
 * (hhea) and kerning (kern, format 0).  Outlines are drawn unhinted, by
 * exact coverage (path.c), and kept once drawn.  Everything read from
 * the file is checked against its size: a broken font gives missing
 * characters, never a fault.
 */
#include <fcntl.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include "draw_impl.h"

#define MAX_FILE        (32u << 20)
#define MAX_PX          512
#define MAX_DEPTH       4               /* composite glyphs within composites */
#define CACHE           512             /* glyphs kept, a font (a power of two) */
#define FONT_DIR        "/share/fonts/"

struct face {
	uint8_t *data;
	size_t size;
	bool owned;                     /* data was read by face_open */
	uint32_t cmap;                  /* the subtable used (0: none) */
	uint32_t loca, glyf, hmtx, kern;
	uint32_t glyf_len;
	int units;                      /* units per em */
	int loca_long;
	int nglyphs, nhmetrics;
	int ascender, descender, line_gap;
	uint32_t kern_pairs, nkern;     /* kern pairs, and how many */
};

struct cached {
	uint32_t ch;
	bool used;
	struct glyph g;
};

struct ttfont {
	struct font f;
	struct face *face;
	float scale;                    /* pixels a unit */
	struct cached cache[CACHE];
};

/* -------------------------------------------------------------- reading */

static unsigned u8(const struct face *t, uint32_t o)
{
	return o < t->size ? t->data[o] : 0;
}

static unsigned u16(const struct face *t, uint32_t o)
{
	return u8(t, o) << 8 | u8(t, o + 1);
}

static int s16(const struct face *t, uint32_t o)
{
	return (int16_t)u16(t, o);
}

static uint32_t u32(const struct face *t, uint32_t o)
{
	return (uint32_t)u16(t, o) << 16 | u16(t, o + 2);
}

/* Where the table tag starts (0: none, or not all in the file). */
static uint32_t table(const struct face *t, const char *tag, uint32_t *len)
{
	unsigned n = u16(t, 4);
	for (unsigned i = 0; i < n; i++) {
		uint32_t rec = 12 + 16 * i;
		if (rec + 16 > t->size || memcmp(t->data + rec, tag, 4) != 0)
			continue;
		uint32_t off = u32(t, rec + 8), size = u32(t, rec + 12);
		if (off >= t->size || size > t->size - off)
			return 0;
		if (len)
			*len = size;
		return off;
	}
	return 0;
}

/* -------------------------------------------------------------- faces */

/* The best character map: Unicode, all of it if there is one. */
static uint32_t find_cmap(const struct face *t)
{
	uint32_t cmap = table(t, "cmap", NULL), best = 0;
	int best_rank = 0;
	if (!cmap)
		return 0;
	unsigned n = u16(t, cmap + 2);
	for (unsigned i = 0; i < n; i++) {
		uint32_t rec = cmap + 4 + 8 * i;
		unsigned platform = u16(t, rec), encoding = u16(t, rec + 2);
		uint32_t sub = cmap + u32(t, rec + 4);
		unsigned format = u16(t, sub);
		int rank = 0;
		if (format == 12 && (platform == 0 || (platform == 3 && encoding == 10)))
			rank = 2;
		else if (format == 4 && (platform == 0 || (platform == 3 && encoding == 1)))
			rank = 1;
		if (rank > best_rank) {
			best = sub;
			best_rank = rank;
		}
	}
	return best;
}

struct face *face_load(const void *data, size_t size)
{
	struct face *t = calloc(1, sizeof(*t));
	if (!t)
		return NULL;
	t->data = (uint8_t *)data;
	t->size = size;
	uint32_t head = table(t, "head", NULL), hhea = table(t, "hhea", NULL);
	uint32_t maxp = table(t, "maxp", NULL), kern = table(t, "kern", NULL);
	t->loca = table(t, "loca", NULL);
	t->glyf = table(t, "glyf", &t->glyf_len);
	t->hmtx = table(t, "hmtx", NULL);
	t->cmap = find_cmap(t);
	t->units = head ? u16(t, head + 18) : 0;
	if (!head || !hhea || !maxp || !t->loca || !t->glyf || !t->hmtx || !t->cmap ||
	    t->units < 16 || t->units > 16384) {
		free(t);
		return NULL;
	}
	t->loca_long = s16(t, head + 50);
	t->nglyphs = u16(t, maxp + 4);
	t->ascender = s16(t, hhea + 4);
	t->descender = s16(t, hhea + 6);
	t->line_gap = s16(t, hhea + 8);
	t->nhmetrics = u16(t, hhea + 34);
	if (kern && u16(t, kern) == 0 && u16(t, kern + 2) >= 1) {
		uint32_t sub = kern + 4;
		unsigned coverage = u16(t, sub + 4);
		if ((coverage >> 8) == 0 && (coverage & 0x7) == 1) {    /* horizontal, kerning */
			t->nkern = u16(t, sub + 6);
			t->kern_pairs = sub + 14;
		}
	}
	return t;
}

struct face *face_open(const char *path)
{
	char buf[128];
	if (!strchr(path, '/') && strlen(path) + sizeof(FONT_DIR) + 4 < sizeof(buf)) {
		strcpy(buf, FONT_DIR);          /* a name: one of the system's fonts */
		strcat(buf, path);
		if (!strchr(path, '.'))
			strcat(buf, ".ttf");
		path = buf;
	}
	int fd = open(path, O_RDONLY);
	struct stat st;
	if (fd < 0)
		return NULL;
	uint8_t *data = NULL;
	size_t got = 0;
	if (fstat(fd, &st) == 0 && st.st_size > 0 && (uint64_t)st.st_size <= MAX_FILE &&
	    (data = malloc(st.st_size))) {
		while (got < (size_t)st.st_size) {
			ssize_t r = read(fd, data + got, st.st_size - got);
			if (r <= 0)
				break;
			got += r;
		}
	}
	close(fd);
	struct face *t = data && got == (size_t)st.st_size ? face_load(data, got) : NULL;
	if (!t) {
		free(data);
		return NULL;
	}
	t->owned = true;
	return t;
}

void face_close(struct face *t)
{
	if (!t)
		return;
	if (t->owned)
		free(t->data);
	free(t);
}

/* ----------------------------------------------------------- characters */

/* The glyph of a character (0, the "missing" glyph, if none). */
static unsigned glyph_index(const struct face *t, uint32_t ch)
{
	uint32_t sub = t->cmap;
	if (u16(t, sub) == 12) {
		uint32_t lo = 0, hi = u32(t, sub + 12);
		while (lo < hi) {               /* the groups are in order */
			uint32_t mid = lo + (hi - lo) / 2, g = sub + 16 + 12 * mid;
			if (ch < u32(t, g))
				hi = mid;
			else if (ch > u32(t, g + 4))
				lo = mid + 1;
			else
				return u32(t, g + 8) + (ch - u32(t, g));
		}
		return 0;
	}
	if (ch > 0xffff)
		return 0;
	unsigned segs = u16(t, sub + 6) / 2;
	uint32_t ends = sub + 14, starts = ends + 2 * segs + 2;
	uint32_t deltas = starts + 2 * segs, ranges = deltas + 2 * segs;
	unsigned lo = 0, hi = segs;
	while (lo < hi) {                       /* the first segment ending at or after ch */
		unsigned mid = (lo + hi) / 2;
		if (u16(t, ends + 2 * mid) < ch)
			lo = mid + 1;
		else
			hi = mid;
	}
	if (lo == segs || u16(t, starts + 2 * lo) > ch)
		return 0;
	unsigned range = u16(t, ranges + 2 * lo), delta = u16(t, deltas + 2 * lo);
	if (!range)
		return (ch + delta) & 0xffff;
	unsigned g = u16(t, ranges + 2 * lo + range + 2 * (ch - u16(t, starts + 2 * lo)));
	return g ? (g + delta) & 0xffff : 0;
}

/* Where glyph g's outline is in glyf, and how long (0: none, as a space). */
static uint32_t glyph_at(const struct face *t, unsigned g, uint32_t *len)
{
	if (g >= (unsigned)t->nglyphs)
		return 0;
	uint32_t a, b;
	if (t->loca_long) {
		a = u32(t, t->loca + 4 * g);
		b = u32(t, t->loca + 4 * g + 4);
	} else {
		a = 2 * u16(t, t->loca + 2 * g);
		b = 2 * u16(t, t->loca + 2 * g + 2);
	}
	if (b <= a || b > t->glyf_len)
		return 0;
	*len = b - a;
	return t->glyf + a;
}

static int advance(const struct face *t, unsigned g)
{
	if (!t->nhmetrics)
		return 0;
	unsigned i = g < (unsigned)t->nhmetrics ? g : (unsigned)t->nhmetrics - 1;
	return u16(t, t->hmtx + 4 * i);
}

/* ------------------------------------------------------------- outlines */

/* An affine map, from a glyph's units to the path's. */
struct xform {
	float a, b, c, d, e, f;         /* x' = a x + c y + e, y' = b x + d y + f */
};

static void xpoint(const struct xform *m, float x, float y, float *ox, float *oy)
{
	*ox = m->a * x + m->c * y + m->e;
	*oy = m->b * x + m->d * y + m->f;
}

/* Move to (how 0), a line to (1) or a curve through cx, cy to (2) x, y. */
static void path_point(struct draw_path *p, const struct xform *m, int how, float cx, float cy,
		       float x, float y)
{
	float px, py, qx, qy;
	xpoint(m, x, y, &px, &py);
	if (how == 0) {
		draw_move(p, px, py);
	} else if (how == 1) {
		draw_line_to(p, px, py);
	} else {
		xpoint(m, cx, cy, &qx, &qy);
		draw_quad_to(p, qx, qy, px, py);
	}
}

/*
 * A simple glyph's contours, added to p.  Points are on the curve or
 * off it (a quadratic's control point); between two off it, a point on
 * it is implied, half-way.
 */
static bool simple(const struct face *t, uint32_t o, uint32_t len, const struct xform *m,
		   struct draw_path *p)
{
	int ncont = s16(t, o);
	uint32_t ends = o + 10, end = o + len;
	if (ncont <= 0)
		return true;
	unsigned npts = u16(t, ends + 2 * (ncont - 1)) + 1;
	uint32_t ins = ends + 2 * ncont, q = ins + 2 + u16(t, ins);
	if (npts > 0xffff || q > end)
		return false;
	uint8_t *flags = malloc(npts);
	float *xy = malloc(npts * 2 * sizeof(float));
	if (!flags || !xy) {
		free(flags);
		free(xy);
		return false;
	}
	for (unsigned i = 0; i < npts && q < end;) {    /* flags, some repeated */
		unsigned f = u8(t, q++), rep = f & 8 ? u8(t, q++) : 0;
		for (unsigned k = 0; k <= rep && i < npts; k++)
			flags[i++] = f;
	}
	for (int axis = 0; axis < 2; axis++) {          /* x, then y, each a change */
		int v = 0;
		unsigned is_byte = axis ? 4 : 2, same = axis ? 32 : 16;
		for (unsigned i = 0; i < npts; i++) {
			unsigned f = flags[i];
			if (f & is_byte) {
				v += f & same ? (int)u8(t, q) : -(int)u8(t, q);
				q += 1;
			} else if (!(f & same)) {
				v += s16(t, q);
				q += 2;
			}
			xy[2 * i + axis] = v;
		}
	}
	bool ok = q <= end;
	for (unsigned c = 0, start = 0; ok && c < (unsigned)ncont; c++) {
		unsigned last = u16(t, ends + 2 * c);
		if (last < start || last >= npts) {
			ok = false;
			break;
		}
		const float *pt = xy + 2 * start;
		const uint8_t *on = flags + start;
		unsigned n = last - start + 1, i = 0;
		start = last + 1;
		/*
		 * Start on the first point if it is on the curve, else on the
		 * last if that is (and end there), else half-way between them.
		 */
		float sx, sy, cx = 0, cy = 0;
		if (on[0] & 1) {
			sx = pt[0], sy = pt[1], i = 1;
		} else if (on[n - 1] & 1) {
			sx = pt[2 * n - 2], sy = pt[2 * n - 1], n--;
		} else {
			sx = (pt[0] + pt[2 * n - 2]) / 2, sy = (pt[1] + pt[2 * n - 1]) / 2;
		}
		bool off = false;
		path_point(p, m, 0, 0, 0, sx, sy);
		for (; i < n; i++) {
			float x = pt[2 * i], y = pt[2 * i + 1];
			if (on[i] & 1) {
				path_point(p, m, off ? 2 : 1, cx, cy, x, y);
				off = false;
			} else {
				if (off)                /* the implied point between */
					path_point(p, m, 2, cx, cy, (cx + x) / 2, (cy + y) / 2);
				cx = x, cy = y;
				off = true;
			}
		}
		path_point(p, m, off ? 2 : 1, cx, cy, sx, sy);
		draw_close(p);
	}
	free(flags);
	free(xy);
	return ok;
}

static bool outline(const struct face *t, unsigned g, const struct xform *m,
		    struct draw_path *p, int depth);

/* A composite glyph: others, each moved (and perhaps scaled), added to p. */
static bool composite(const struct face *t, uint32_t o, uint32_t len, const struct xform *m,
		      struct draw_path *p, int depth)
{
	uint32_t q = o + 10, end = o + len;
	unsigned f;
	do {
		if (q + 4 > end)
			return false;
		f = u16(t, q);
		unsigned g = u16(t, q + 2);
		q += 4;
		float dx = 0, dy = 0;
		if (f & 1) {                    /* the offsets are words */
			dx = s16(t, q), dy = s16(t, q + 2);
			q += 4;
		} else {
			dx = (int8_t)u8(t, q), dy = (int8_t)u8(t, q + 1);
			q += 2;
		}
		if (!(f & 2))
			dx = dy = 0;            /* (points to match: not done) */
		float a = 1, b = 0, c = 0, d = 1;
		if (f & 8) {                    /* one scale */
			a = d = s16(t, q) / 16384.0f;
			q += 2;
		} else if (f & 0x40) {          /* x's and y's */
			a = s16(t, q) / 16384.0f, d = s16(t, q + 2) / 16384.0f;
			q += 4;
		} else if (f & 0x80) {          /* two by two */
			a = s16(t, q) / 16384.0f, b = s16(t, q + 2) / 16384.0f;
			c = s16(t, q + 4) / 16384.0f, d = s16(t, q + 6) / 16384.0f;
			q += 8;
		}
		struct xform n = {
			m->a * a + m->c * b, m->b * a + m->d * b,
			m->a * c + m->c * d, m->b * c + m->d * d,
			m->a * dx + m->c * dy + m->e, m->b * dx + m->d * dy + m->f,
		};
		if (!outline(t, g, &n, p, depth + 1))
			return false;
	} while (f & 0x20);                     /* more */
	return true;
}

static bool outline(const struct face *t, unsigned g, const struct xform *m,
		    struct draw_path *p, int depth)
{
	uint32_t len = 0, o = glyph_at(t, g, &len);
	if (!o)
		return true;                    /* nothing to draw */
	if (depth > MAX_DEPTH || len < 10)
		return false;
	return s16(t, o) >= 0 ? simple(t, o, len, m, p) : composite(t, o, len, m, p, depth);
}

/* ---------------------------------------------------------------- fonts */

/* Draw character ch's glyph (its picture malloc'd), as the font's size. */
static bool render(const struct ttfont *tf, uint32_t ch, struct glyph *out)
{
	const struct face *t = tf->face;
	float s = tf->scale;
	unsigned g = glyph_index(t, ch);
	*out = (struct glyph){ .advance = (int)roundf(advance(t, g) * s) };
	uint32_t len = 0, o = glyph_at(t, g, &len);
	if (!o || len < 10)
		return true;                    /* (a space) */
	/* The bounds the font gives, in pixels, with y down. */
	int left = (int)floorf(s16(t, o + 2) * s), right = (int)ceilf(s16(t, o + 6) * s);
	int top = (int)floorf(-s16(t, o + 8) * s), bottom = (int)ceilf(-s16(t, o + 4) * s);
	if (right <= left || bottom <= top || right - left > 4 * MAX_PX ||
	    bottom - top > 4 * MAX_PX)
		return true;
	struct draw_path p;
	draw_path_init(&p);
	struct xform m = { s, 0, 0, -s, -left, -top };
	int w = right - left, h = bottom - top;
	uint8_t *alpha = malloc((size_t)w * h);
	bool ok = alpha && outline(t, g, &m, &p, 0) && !p.failed &&
		  path_mask(&p, 0, 0, w, h, alpha);
	draw_path_free(&p);
	if (!ok) {
		free(alpha);
		return false;
	}
	out->w = w, out->h = h, out->left = left, out->top = top;
	out->alpha = alpha;
	return true;
}

static bool tt_glyph(const struct font *f, uint32_t ch, struct glyph *g)
{
	struct ttfont *tf = f->data;
	struct cached *c = &tf->cache[(ch ^ ch >> 9) & (CACHE - 1)];
	if (!c->used || c->ch != ch) {
		struct glyph ng;
		if (!render(tf, ch, &ng))
			return false;
		if (c->used)
			free((void *)c->g.alpha);
		*c = (struct cached){ ch, true, ng };
	}
	*g = c->g;
	return true;
}

static int tt_kern(const struct font *f, uint32_t a, uint32_t b)
{
	const struct ttfont *tf = f->data;
	const struct face *t = tf->face;
	if (!t->nkern)
		return 0;
	uint32_t key = glyph_index(t, a) << 16 | glyph_index(t, b);
	uint32_t lo = 0, hi = t->nkern;
	while (lo < hi) {                       /* the pairs are in order */
		uint32_t mid = lo + (hi - lo) / 2, o = t->kern_pairs + 6 * mid;
		uint32_t k = u32(t, o);
		if (k < key)
			lo = mid + 1;
		else if (k > key)
			hi = mid;
		else
			return (int)roundf(s16(t, o + 4) * tf->scale);
	}
	return 0;
}

struct font *font_new(struct face *t, float px)
{
	if (!t || !(px >= 1 && px <= MAX_PX))
		return NULL;
	struct ttfont *tf = calloc(1, sizeof(*tf));
	if (!tf)
		return NULL;
	float s = px / t->units;
	tf->face = t;
	tf->scale = s;
	int ascent = (int)ceilf(t->ascender * s), descent = (int)ceilf(-t->descender * s);
	tf->f = (struct font){ .height = ascent + descent + (int)roundf(t->line_gap * s),
			       .ascent = ascent, .glyph = tt_glyph, .kern = tt_kern,
			       .data = tf, .scale = 1 };
	return &tf->f;
}

void font_free(struct font *f)
{
	if (!f || f->glyph != tt_glyph)
		return;                         /* (not one of ours: built in) */
	struct ttfont *tf = f->data;
	for (int i = 0; i < CACHE; i++)
		if (tf->cache[i].used)
			free((void *)tf->cache[i].g.alpha);
	free(tf);
}

const struct font *font_named(const char *name, float px)
{
	static struct { char name[32]; struct face *face; } faces[8];  /* face 0: no such */
	static struct { struct face *face; float px; struct font *font; } fonts[32];
	int i = 0;
	while (i < 8 && faces[i].name[0] && strcmp(faces[i].name, name) != 0)
		i++;
	if (i < 8 && !faces[i].name[0] && strlen(name) < sizeof(faces[i].name)) {
		const char *file = strcmp(name, "sans") == 0 ? "DejaVuSans" :
				   strcmp(name, "sans-bold") == 0 ? "DejaVuSans-Bold" :
				   strcmp(name, "mono") == 0 ? "DejaVuSansMono" :
				   strcmp(name, "mono-bold") == 0 ? "DejaVuSansMono-Bold" : name;
		strcpy(faces[i].name, name);
		faces[i].face = face_open(file);
	}
	struct face *t = i < 8 ? faces[i].face : NULL;
	struct font *f = NULL;
	for (int k = 0; t && k < 32 && !f; k++) {
		if (!fonts[k].face && (fonts[k].font = font_new(t, px))) {
			fonts[k].face = t;
			fonts[k].px = px;
		}
		if (fonts[k].face == t && fonts[k].px == px)
			f = fonts[k].font;
	}
	return f ? f : font_builtin((int)(px / 16 + 0.5f));
}
