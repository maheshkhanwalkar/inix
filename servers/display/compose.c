/*
 * The picture on the screen.
 *
 * Everything is drawn into a copy of the screen in memory (the back
 * buffer), as XRGB8888, and what changed is copied to the framebuffer:
 * that is mapped write-combining, quick to write and slow to read, so
 * nothing ever reads it.  What changed is kept as a few rectangles (the
 * damage).  At a frame each is painted bottom to top: the background (a
 * shade from top to bottom), then each surface (its shadow and frame,
 * then its pixels), then the pointer;
 * painting starts at the topmost surface that hides all of the rectangle,
 * so that windows underneath cost nothing.
 *
 * A frame comes at most every FRAME_NS, and only if something changed or
 * a client waits for one.  While another session has the screen nothing
 * is drawn, and clients' frames wait, which stops their animations;
 * getting the screen back draws all of it.
 */
#include <stdlib.h>
#include <string.h>
#include <inix/sys.h>
#include "display.h"

#define FRAME_NS        16666667ull     /* 60 frames a second */
#define MAX_DAMAGE      16
#define WALL_TOP        0x3d4c66        /* the background shades down */
#define WALL_BOTTOM     0x171b22

int screen_w, screen_h;
static uint8_t *fb;                     /* the framebuffer, write-combining */
static uint32_t fb_pitch;               /* bytes */
static uint8_t red_shift, green_shift, blue_shift;
static uint32_t *back;                  /* the picture, screen_w pixels a row */
static struct rect dmg[MAX_DAMAGE];
static int ndmg;
static bool active;                     /* the screen is ours */
static uint64_t next_frame;
static uint32_t *wall;                  /* the background's color, a row */

int compose_init(int fb_handle)
{
	struct sys_bootinfo bi;
	if (sys_bootinfo(&bi) < 0 || !bi.fb_phys || bi.fb_pitch < bi.fb_width * 4)
		return -1;      /* none, or not 32 bits a pixel */
	long va = sys_vm_map_phys(fb_handle, bi.fb_phys, bi.fb_size, MAP_WRITE_COMBINE);
	if (va < 0)
		return -1;
	fb = (uint8_t *)va;
	fb_pitch = bi.fb_pitch;
	screen_w = bi.fb_width;
	screen_h = bi.fb_height;
	red_shift = bi.fb_red_shift;
	green_shift = bi.fb_green_shift;
	blue_shift = bi.fb_blue_shift;
	back = malloc((size_t)screen_w * screen_h * 4);
	wall = malloc((size_t)screen_h * 4);
	if (!back || !wall)
		return -1;
	for (int y = 0; y < screen_h; y++) {
		unsigned t = (unsigned)(y * 256 / (screen_h > 1 ? screen_h - 1 : 1)), c = 0;
		for (int sh = 0; sh < 24; sh += 8)
			c |= (((WALL_TOP >> sh & 0xff) * (256 - t) + (WALL_BOTTOM >> sh & 0xff) * t)
			      >> 8) << sh;
		wall[y] = c;
	}
	return 0;
}

void damage(struct rect r)
{
	r = rect_and(r, (struct rect){ 0, 0, screen_w, screen_h });
	if (r.w == 0)
		return;
	for (int i = 0; i < ndmg; i++) {
		if (rect_covers(dmg[i], r))
			return;
		if (rect_covers(r, dmg[i]))
			dmg[i--] = dmg[--ndmg];
	}
	if (ndmg < MAX_DAMAGE) {
		dmg[ndmg++] = r;
		return;
	}
	for (int i = 1; i < ndmg; i++)  /* too many pieces: one rectangle round them */
		r = rect_or(r, dmg[i]);
	dmg[0] = rect_or(r, dmg[0]);
	ndmg = 1;
}

void damage_surface(const struct surface *s, struct rect r)
{
	r.x += s->r.x;
	r.y += s->r.y;
	damage(rect_and(r, s->r));
}

/* Buffer b's pixels, its top left at x, y on the screen, within clip. */
void blend(uint32_t *dst, int stride, const struct buffer *b, int x0, int y0, struct rect clip)
{
	struct rect r = rect_and((struct rect){ x0, y0, b->width, b->height }, clip);
	for (int y = r.y; y < r.y + r.h; y++) {
		const uint32_t *src = b->pixels + (size_t)(y - y0) * b->stride + (r.x - x0);
		uint32_t *d = dst + (size_t)y * stride + r.x;
		if (b->format == DPY_XRGB8888) {
			memcpy(d, src, r.w * 4);
			continue;
		}
		for (int x = 0; x < r.w; x++) {         /* premultiplied: over */
			uint32_t p = src[x], a = p >> 24;
			if (a == 255) {
				d[x] = p;
			} else if (a) {
				uint32_t q = d[x], k = 256 - a;
				d[x] = p + ((((q & 0xff00ff) * k) >> 8) & 0xff00ff) +
				       ((((q & 0x00ff00) * k) >> 8) & 0x00ff00);
			}
		}
	}
}

/* Does s hide all of r?  (A toplevel's frame is opaque too, but its corners.) */
static bool hides(const struct surface *s, struct rect r)
{
	return s->buf->format == DPY_XRGB8888 && rect_covers(wm_opaque(s), r);
}

/* Paint r of the picture into dst (stride pixels a row). */
static void paint(struct rect r, uint32_t *dst, int stride, bool pointer)
{
	struct surface *s, *from = NULL;
	TAILQ_FOREACH_REVERSE(s, &stack, surface_list, stack) {
		if (hides(s, r)) {
			from = s;
			break;
		}
	}
	if (!from) {
		for (int y = r.y; y < r.y + r.h; y++)
			for (int x = 0; x < r.w; x++)
				dst[(size_t)y * stride + r.x + x] = wall[y];
		from = TAILQ_FIRST(&stack);
	}
	for (s = from; s; s = TAILQ_NEXT(s, stack)) {
		struct rect f = rect_and(wm_extent(s), r);
		if (f.w == 0)
			continue;
		wm_draw_frame(s, dst, stride, f);
		blend(dst, stride, s->buf, s->r.x, s->r.y, f);
	}
	if (pointer)
		wm_draw_cursor(dst, stride, r);
}

/* Copy r of the back buffer to the framebuffer. */
static void output(struct rect r)
{
	bool native = red_shift == 16 && green_shift == 8 && blue_shift == 0;
	for (int y = r.y; y < r.y + r.h; y++) {
		const uint32_t *src = back + (size_t)y * screen_w + r.x;
		uint32_t *d = (uint32_t *)(fb + (size_t)y * fb_pitch) + r.x;
		if (native) {
			memcpy(d, src, r.w * 4);
			continue;
		}
		for (int x = 0; x < r.w; x++) {
			uint32_t p = src[x];
			d[x] = ((p >> 16 & 0xff) << red_shift) | ((p >> 8 & 0xff) << green_shift) |
			       ((p & 0xff) << blue_shift);
		}
	}
}

uint64_t compose_tick(uint64_t now)
{
	if (!active || (!ndmg && !frames_wanted()))
		return 0;
	if (now < next_frame)
		return next_frame;
	for (int i = 0; i < ndmg; i++) {
		paint(dmg[i], back, screen_w, true);
		output(dmg[i]);
	}
	ndmg = 0;
	next_frame = now + FRAME_NS;
	frames_shown(now / 1000000);
	return 0;
}

void compose_active(bool on)
{
	active = on;
	ndmg = 0;
	if (on) {
		damage((struct rect){ 0, 0, screen_w, screen_h });
		next_frame = 0;
	}
}

void compose_all(uint32_t *dst, bool pointer)
{
	paint((struct rect){ 0, 0, screen_w, screen_h }, dst, screen_w, pointer);
}
