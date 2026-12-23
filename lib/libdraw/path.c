/*
 * Paths, and filling them anti-aliased (see <inix/draw.h>).
 *
 * Curves are made into lines no more than a tenth of a pixel from
 * them.  A fill works out, for each pixel, how much of it is inside, by
 * accumulation (as font-rs does, after libart): each line adds, to the
 * pixels of each row it crosses, the signed area it covers there and
 * the full height it crosses to the pixel after; summing a row from the
 * left then gives each pixel's coverage, positive or negative by which
 * way round the path goes.  Coverage is its size, at most one, so parts
 * drawn the same way round add up to all of a pixel, and a part drawn
 * the other way round cancels: a hole.
 *
 * A stroke is filled: a rectangle along each line and a circle at each
 * end, all the same way round, so that they join.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "draw_impl.h"

#define TOLERANCE       0.1f    /* how far a line may be from its curve, in pixels */
#define KAPPA           0.5522847498f   /* control points of a quarter circle */

void draw_path_init(struct draw_path *p)
{
	*p = (struct draw_path){ 0 };
}

void draw_path_free(struct draw_path *p)
{
	free(p->seg);
	*p = (struct draw_path){ 0 };
}

void draw_path_reset(struct draw_path *p)
{
	p->n = 0;
	p->failed = false;
}

static void segment(struct draw_path *p, float x0, float y0, float x1, float y1)
{
	if (p->n == p->max) {
		size_t max = p->max ? p->max * 2 : 64;
		float *seg = realloc(p->seg, max * 4 * sizeof(float));
		if (!seg) {
			p->failed = true;
			return;
		}
		p->seg = seg;
		p->max = max;
	}
	float *s = &p->seg[p->n++ * 4];
	s[0] = x0, s[1] = y0, s[2] = x1, s[3] = y1;
}

void draw_move(struct draw_path *p, float x, float y)
{
	draw_close(p);
	p->x = p->x0 = x;
	p->y = p->y0 = y;
}

void draw_line_to(struct draw_path *p, float x, float y)
{
	segment(p, p->x, p->y, x, y);
	p->x = x;
	p->y = y;
}

/* How many lines for a curve that strays 'dev' pixels from its chord. */
static int pieces(float dev)
{
	int n = (int)ceilf(sqrtf(dev / TOLERANCE));
	return n < 1 ? 1 : n > 100 ? 100 : n;
}

void draw_quad_to(struct draw_path *p, float cx, float cy, float x, float y)
{
	float x0 = p->x, y0 = p->y;
	int n = pieces(hypotf(x0 - 2 * cx + x, y0 - 2 * cy + y) / 4);
	for (int i = 1; i <= n; i++) {
		float t = (float)i / n, u = 1 - t;
		draw_line_to(p, u * u * x0 + 2 * u * t * cx + t * t * x,
			     u * u * y0 + 2 * u * t * cy + t * t * y);
	}
}

void draw_cubic_to(struct draw_path *p, float c1x, float c1y, float c2x, float c2y,
		   float x, float y)
{
	float x0 = p->x, y0 = p->y;
	float d1 = hypotf(x0 - 2 * c1x + c2x, y0 - 2 * c1y + c2y);
	float d2 = hypotf(c1x - 2 * c2x + x, c1y - 2 * c2y + y);
	int n = pieces(0.75f * (d1 > d2 ? d1 : d2));
	for (int i = 1; i <= n; i++) {
		float t = (float)i / n, u = 1 - t;
		float a = u * u * u, b = 3 * u * u * t, c = 3 * u * t * t, e = t * t * t;
		draw_line_to(p, a * x0 + b * c1x + c * c2x + e * x, a * y0 + b * c1y + c * c2y + e * y);
	}
}

void draw_close(struct draw_path *p)
{
	if (p->x != p->x0 || p->y != p->y0)
		draw_line_to(p, p->x0, p->y0);
}

/* Clockwise (on the screen, y down), as the ellipse is. */
void draw_path_rect(struct draw_path *p, float x, float y, float w, float h, float r)
{
	if (r > w / 2)
		r = w / 2;
	if (r > h / 2)
		r = h / 2;
	if (r <= 0) {
		draw_move(p, x, y);
		draw_line_to(p, x + w, y);
		draw_line_to(p, x + w, y + h);
		draw_line_to(p, x, y + h);
		draw_close(p);
		return;
	}
	float k = r * (1 - KAPPA);
	draw_move(p, x + r, y);
	draw_line_to(p, x + w - r, y);
	draw_cubic_to(p, x + w - k, y, x + w, y + k, x + w, y + r);
	draw_line_to(p, x + w, y + h - r);
	draw_cubic_to(p, x + w, y + h - k, x + w - k, y + h, x + w - r, y + h);
	draw_line_to(p, x + r, y + h);
	draw_cubic_to(p, x + k, y + h, x, y + h - k, x, y + h - r);
	draw_line_to(p, x, y + r);
	draw_cubic_to(p, x, y + k, x + k, y, x + r, y);
	draw_close(p);
}

void draw_path_ellipse(struct draw_path *p, float cx, float cy, float rx, float ry)
{
	float kx = rx * KAPPA, ky = ry * KAPPA;
	draw_move(p, cx + rx, cy);
	draw_cubic_to(p, cx + rx, cy + ky, cx + kx, cy + ry, cx, cy + ry);
	draw_cubic_to(p, cx - kx, cy + ry, cx - rx, cy + ky, cx - rx, cy);
	draw_cubic_to(p, cx - rx, cy - ky, cx - kx, cy - ry, cx, cy - ry);
	draw_cubic_to(p, cx + kx, cy - ry, cx + rx, cy - ky, cx + rx, cy);
	draw_close(p);
}

/* ------------------------------------------------------------- filling */

static float clampf(float v, float lo, float hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

/*
 * Add the line from x0, y0 to x1, y1 to the accumulation a (rows of
 * stride floats, w pixels wide and h high); x beyond the sides counts
 * as on them, which is what a pixel inside sees of it.
 */
static void accumulate(float *a, int stride, int w, int h, float x0, float y0, float x1,
		       float y1)
{
	float dir = 1;
	if (y0 == y1)
		return;
	if (y0 > y1) {
		float t = x0; x0 = x1; x1 = t;
		t = y0; y0 = y1; y1 = t;
		dir = -1;
	}
	float dxdy = (x1 - x0) / (y1 - y0), x = x0;
	int ystart = 0;
	if (y0 < 0)
		x -= y0 * dxdy;
	else
		ystart = (int)y0;
	int yend = (int)ceilf(y1) < h ? (int)ceilf(y1) : h;
	for (int y = ystart; y < yend; y++) {
		float *row = a + (size_t)y * stride;
		float dy = fminf((float)(y + 1), y1) - fmaxf((float)y, y0);
		float xnext = x + dxdy * dy, d = dy * dir;
		float xa = clampf(x, 0, w), xb = clampf(xnext, 0, w);
		float lo = fminf(xa, xb), hi = fmaxf(xa, xb);
		int lo_i = (int)lo, hi_c = (int)ceilf(hi);
		if (hi_c <= lo_i + 1) {                 /* within one pixel */
			float xm = 0.5f * (xa + xb) - lo_i;
			row[lo_i] += d - d * xm;
			row[lo_i + 1] += d * xm;
		} else {                                /* across several */
			float s = 1 / (hi - lo), lof = lo - lo_i, hif = hi - hi_c + 1;
			float a0 = 0.5f * s * (1 - lof) * (1 - lof), am = 0.5f * s * hif * hif;
			row[lo_i] += d * a0;
			if (hi_c == lo_i + 2) {
				row[lo_i + 1] += d * (1 - a0 - am);
			} else {
				float a1 = s * (1.5f - lof);
				row[lo_i + 1] += d * (a1 - a0);
				for (int i = lo_i + 2; i < hi_c - 1; i++)
					row[i] += d * s;
				float a2 = a1 + (hi_c - lo_i - 3) * s;
				row[hi_c - 1] += d * (1 - a2 - am);
			}
			row[hi_c] += d * am;
		}
		x = xnext;
	}
}

bool path_mask(const struct draw_path *p, float ox, float oy, int w, int h, uint8_t *mask)
{
	static float *acc;
	static size_t acc_max;

	int stride = w + 2;
	size_t need = (size_t)stride * h;
	if (need > acc_max) {
		float *a = realloc(acc, need * sizeof(float));
		if (!a)
			return false;
		acc = a;
		acc_max = need;
	}
	memset(acc, 0, need * sizeof(float));
	for (size_t i = 0; i < p->n; i++) {
		const float *s = &p->seg[i * 4];
		accumulate(acc, stride, w, h, s[0] + ox, s[1] + oy, s[2] + ox, s[3] + oy);
	}
	for (int y = 0; y < h; y++) {
		const float *row = acc + (size_t)y * stride;
		uint8_t *m = mask + (size_t)y * w;
		float sum = 0;
		for (int x = 0; x < w; x++) {
			sum += row[x];
			m[x] = (uint8_t)(fminf(fabsf(sum), 1) * 255 + 0.5f);
		}
	}
	return true;
}

void draw_fill_path(struct draw *d, const struct draw_path *p, uint32_t color)
{
	static uint8_t *mask;
	static size_t mask_max;

	if (p->failed || !p->n || !(color >> 24))
		return;
	float minx = p->seg[0], maxx = minx, miny = p->seg[1], maxy = miny;
	for (size_t i = 0; i < p->n * 4; i += 2) {
		minx = fminf(minx, p->seg[i]), maxx = fmaxf(maxx, p->seg[i]);
		miny = fminf(miny, p->seg[i + 1]), maxy = fmaxf(maxy, p->seg[i + 1]);
	}
	if (!(maxx - minx < 1e6f && maxy - miny < 1e6f))
		return;                 /* (NaN, or absurd) */
	struct draw_rect r = { (int)floorf(minx) + d->ox, (int)floorf(miny) + d->oy, 0, 0 };
	r.w = (int)ceilf(maxx) + d->ox - r.x;
	r.h = (int)ceilf(maxy) + d->oy - r.y;
	r = rect_and(r, d->clip);
	if (r.w == 0)
		return;

	size_t need = (size_t)r.w * r.h;
	if (need > mask_max) {
		uint8_t *m = realloc(mask, need);
		if (!m)
			return;
		mask = m;
		mask_max = need;
	}
	if (path_mask(p, d->ox - r.x, d->oy - r.y, r.w, r.h, mask))
		blend_mask(d, r.x, r.y, r.w, r.h, mask, color);
}

/* ------------------------------------------------------------ stroking */

/* A polygon clockwise: from the four corners given, either way round. */
static void quad(struct draw_path *o, const float *c)
{
	float area = 0;
	for (int i = 0; i < 4; i++) {
		int j = (i + 1) % 4;
		area += c[2 * i] * c[2 * j + 1] - c[2 * j] * c[2 * i + 1];
	}
	draw_move(o, c[0], c[1]);
	for (int i = 1; i < 4; i++) {
		int k = area >= 0 ? i : 4 - i;
		draw_line_to(o, c[2 * k], c[2 * k + 1]);
	}
	draw_close(o);
}

/* A circle as a polygon of enough sides, clockwise. */
static void disc(struct draw_path *o, float cx, float cy, float r)
{
	int n = (int)(r * 2) + 8;
	n = n > 64 ? 64 : n;
	draw_move(o, cx + r, cy);
	for (int i = 1; i < n; i++) {
		float a = 2 * (float)M_PI * i / n;
		draw_line_to(o, cx + r * cosf(a), cy + r * sinf(a));
	}
	draw_close(o);
}

void draw_stroke_path(struct draw *d, const struct draw_path *p, float width, uint32_t color)
{
	struct draw_path o;
	float h = width / 2;
	if (p->failed || width <= 0)
		return;
	draw_path_init(&o);
	for (size_t i = 0; i < p->n; i++) {
		const float *s = &p->seg[i * 4];
		float dx = s[2] - s[0], dy = s[3] - s[1], len = hypotf(dx, dy);
		if (len > 0) {
			float nx = -dy / len * h, ny = dx / len * h;
			float c[8] = { s[0] + nx, s[1] + ny, s[2] + nx, s[3] + ny,
				       s[2] - nx, s[3] - ny, s[0] - nx, s[1] - ny };
			quad(&o, c);
		}
		/* Round ends and joins: a disc where each part starts, and at each end. */
		if (i == 0 || p->seg[i * 4 - 2] != s[0] || p->seg[i * 4 - 1] != s[1])
			disc(&o, s[0], s[1], h);
		disc(&o, s[2], s[3], h);
	}
	draw_fill_path(d, &o, color);
	draw_path_free(&o);
}

/* ---------------------------------------------------------- shorthands */

void draw_line(struct draw *d, float x0, float y0, float x1, float y1, float width,
	       uint32_t color)
{
	struct draw_path p;
	draw_path_init(&p);
	draw_move(&p, x0, y0);
	draw_line_to(&p, x1, y1);
	draw_stroke_path(d, &p, width, color);
	draw_path_free(&p);
}

void draw_round_rect(struct draw *d, struct draw_rect r, float radius, uint32_t color)
{
	struct draw_path p;
	draw_path_init(&p);
	draw_path_rect(&p, r.x, r.y, r.w, r.h, radius);
	draw_fill_path(d, &p, color);
	draw_path_free(&p);
}

void draw_circle(struct draw *d, float cx, float cy, float radius, uint32_t color)
{
	struct draw_path p;
	draw_path_init(&p);
	draw_path_ellipse(&p, cx, cy, radius, radius);
	draw_fill_path(d, &p, color);
	draw_path_free(&p);
}
