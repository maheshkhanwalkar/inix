/*
 * i915: Intel's integrated graphics, Gen 9 and 9.5 (Skylake to Comet
 * Lake: HD and UHD Graphics 5xx and 6xx), served as Linux's DRM
 * interface by libdrmsrv (share/doc/drivers.md, 17.9).
 *
 *   i915                 serve /dev/dri, for whoever started us (init)
 *   i915 -m dir          start it, and mount it at dir (root, by hand)
 *   i915 -i              say what the GPU is and what is on the display
 *
 * The firmware (UEFI's GOP) has lit the built-in panel: a pipe feeds
 * the eDP transcoder and DDI A, showing a framebuffer in stolen memory
 * through the pipe's primary plane (info.c).  The driver keeps the
 * panel's timings, and shows buffers of its own through the plane, of
 * the panel's size or smaller, scaled by the pipe.  The VBT's other
 * ports (HDMI, DisplayPort) each have a pipe of their own, which we
 * light (modeset.c) when a mode is set on them.  The GPU's own engines (3D)
 * are not done yet.
 *
 * Buffers are DMA memory objects, write-combining (MEMOBJ_WC: the
 * display does not look in the CPUs' caches), each at an address of the
 * global GTT, whose entries are its pages' addresses (as the IOMMU has
 * them, which are the physical ones).  The firmware's own entries are
 * left as they are: ours are above the aperture's 256 MiB.  A plane's
 * registers count from the next vertical blank after its surface's is
 * written (PLANE_SURF), and the pipe interrupts at each (by MSI), for
 * the flips' events.  Shown nothing (a master went, its framebuffer
 * with it), the panel's plane is off: black, until the next is shown
 * (a desktop after its login screen), not the console's old screen in
 * the firmware's framebuffer.  That is shown again when we are told to
 * end, for the console that draws there then.
 *
 * Registers: i915reg.h, from Intel's public manuals.
 */
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>
#include <drm/i915_drm.h>
#include <inix/drmsrv.h>
#include <inix/ipc.h>
#include <inix/pci.h>
#include <inix/server.h>
#include <inix/sys.h>
#include <inix/thread.h>
#include "i915.h"
#include "i915reg.h"

struct pci_dev i915_dev;
volatile uint8_t *i915_regs;
uint64_t i915_regs_size;

int i915_dma_res;                       /* our PCI function's device resource */
uint64_t i915_gtt_size;                 /* what the global GTT reaches, in bytes */
static struct vbt vbt;                  /* the board's wiring */

/*
 * A pipe, and the output it feeds: the panel's is the firmware's; each
 * other port (HDMI, DisplayPort) has another, and a DPLL.  Each has a part of the display's
 * buffer (the planes' fetches wait there): its plane's, then its
 * cursor's 8 blocks.
 */
#define NPIPES          3
#define CURSOR_SIZE     64
#define CURSOR_BYTES    (CURSOR_SIZE * CURSOR_SIZE * 4)
#define DDB_BLOCKS      892     /* (896, less 4 for the bypass path's) */

struct pipe {
	int n;                          /* A, B, C: 0, 1, 2 */
	bool panel;                     /* (else HDMI, or DisplayPort if dp) */
	bool dp;
	int lanes;                      /* (DisplayPort) the link: its lanes, rate, framing */
	uint32_t link_khz;
	bool enhanced;
	struct drm_crtc *crtc;
	struct drm_connector *conn;
	int ddi, pll;
	const struct vbt_port *port;    /* the VBT's (NULL: the panel's, if it says none) */
	bool lit;                       /* its transcoder runs (the panel's always does) */
	struct drm_mode_modeinfo sent;  /* the timings it sends */
	uint32_t shown_w, shown_h;      /* its picture (PIPESRC), scaled to them if smaller */
	uint32_t ddb_first, ddb_last;   /* its part of the display's buffer */
	unsigned underruns;             /* since the last said (underrun) */
	uint64_t underrun_said;
	bool live;                      /* (HDMI) plugged in, as the PCH said last */
	unsigned tries;                 /* (HDMI) looks at the display left, plugged in */
	uint32_t *cursor_pixels;        /* two images, shown in turn (mapped) */
	uint32_t cursor_gtt;
	unsigned cursor_next;           /* the image to make next */
	uint32_t cursor_base;           /* the one shown (0: none) */
	uint64_t blank_at;              /* its last vertical blank's time (sys_clock) */
	unsigned blanks;                /* not yet told to libdrmsrv */
	struct drm_fb *flip;            /* to show once the GPU has drawn it (page_flip) */
};

static struct pipe pipes[NPIPES];
static unsigned npipes;
static struct pipe *panel;              /* the panel's: pipes[0] */
static bool vblank_irqs;

/* The firmware's plane and pipe, as it left them: shown again when we show nothing. */
static struct {
	uint32_t ctl, stride, pos, size, offset, surf;
	uint32_t pipesrc, ps_ctrl, ps_win_pos, ps_win_sz;
} fw;

/* --------------------------------------------------------- the GTT */

/*
 * Our part of the global GTT: from the aperture's end (the firmware's
 * framebuffer is in the aperture) to the GTT's, in pieces of
 * PLANE_SURF_ALIGN, so that any buffer may be shown.
 */
#define GTT_START       (256u << 20)
#define GTT_PIECE       PLANE_SURF_ALIGN
#define GTT_MAX_PIECES  ((4ull << 30) / GTT_PIECE)

static uint64_t gtt_used[GTT_MAX_PIECES / 64];
static uint32_t gtt_pieces;             /* ours, as many as the GTT has room for */
static uint64_t scratch;                /* a page of zeroes: what an unused entry points at */

/* Are [first, first + n) pieces all free? */
static bool gtt_free(uint32_t first, uint32_t n)
{
	for (uint32_t i = first; i < first + n; i++)
		if (gtt_used[i / 64] & (1ull << (i % 64)))
			return false;
	return true;
}

static void gtt_mark(uint32_t first, uint32_t n, bool used)
{
	for (uint32_t i = first; i < first + n; i++) {
		if (used)
			gtt_used[i / 64] |= 1ull << (i % 64);
		else
			gtt_used[i / 64] &= ~(1ull << (i % 64));
	}
}

/*
 * Point all our entries at the scratch page, not at nothing (0): the
 * display reads entries ahead of where it is, past a surface's end, and
 * an entry of 0 is address 0 to it, which the IOMMU stops (as Linux's
 * entries do).
 */
static void gtt_init(void)
{
	volatile uint64_t *e = i915_gtt() + GTT_START / 4096;
	for (uint64_t i = 0; i < (uint64_t)gtt_pieces * (GTT_PIECE / 4096); i++)
		e[i] = scratch | GTT_PRESENT;
	wr(GFX_FLSH_CNTL, 1);
}

/*
 * Give memory object h (size bytes, its pages the device's) an address
 * in the GTT: the address, or 0 if there is no room (or no pages).
 */
uint32_t gtt_map(int h, uint64_t size)
{
	uint32_t n = (size + GTT_PIECE - 1) / GTT_PIECE, first;
	for (first = 0; first + n <= gtt_pieces; first++)
		if (gtt_free(first, n))
			break;
	if (first + n > gtt_pieces)
		return 0;
	size_t npages = size / 4096;
	uint64_t *pages = malloc(npages * sizeof(*pages));
	if (!pages || sys_memobj_pages(h, 0, pages, npages, i915_dma_res) != (long)npages) {
		free(pages);
		return 0;
	}
	uint32_t addr = GTT_START + first * GTT_PIECE;
	volatile uint64_t *e = i915_gtt() + addr / 4096;
	for (size_t i = 0; i < npages; i++)
		e[i] = pages[i] | GTT_PRESENT;
	(void)e[npages - 1];            /* (the writes done before the TLBs are emptied) */
	wr(GFX_FLSH_CNTL, 1);
	free(pages);
	gtt_mark(first, n, true);
	return addr;
}

/*
 * Take memory's pages from [addr, addr + size) of the GTT: the entries
 * point at the scratch page again (gtt_init).
 */
void gtt_unmap(uint32_t addr, uint64_t size)
{
	volatile uint64_t *e = i915_gtt() + addr / 4096;
	for (size_t i = 0; i < size / 4096; i++)
		e[i] = scratch | GTT_PRESENT;
	wr(GFX_FLSH_CNTL, 1);
	gtt_mark((addr - GTT_START) / GTT_PIECE, (size + GTT_PIECE - 1) / GTT_PIECE, false);
}

/* ------------------------------------------------------ the buffers */

static int dumb_create(struct drm_bo *bo)
{
	/* (A linear plane's stride is in 64 bytes.) */
	bo->pitch = (bo->width * 4 + 63) & ~63u;
	bo->size = ((uint64_t)bo->pitch * bo->height + 4095) & ~4095ull;
	struct gem *g = calloc(1, sizeof(*g));
	long h = g ? sys_memobj_create_wc(bo->size, i915_dma_res) : -ENOMEM;
	if (h < 0) {
		free(g);
		return h;
	}
	if (!(g->gtt = gtt_map(h, bo->size))) {
		sys_handle_close(h);
		free(g);
		return -ENOMEM;
	}
	g->wc = true;
	bo->memobj = h;
	bo->priv = g;
	return 0;
}

/*
 * Wait (at most 100 ms: a few frames) until no plane shows [addr, addr
 * + size): a surface written counts from the next vertical blank, and
 * until then the plane shows the one before.
 */
static void plane_leave(uint32_t addr, uint64_t size)
{
	for (unsigned i = 0; i < npipes; i++) {
		if (!pipes[i].lit)
			continue;
		for (int t = 0; t < 100; t++) {
			uint32_t live = rd(PLANE_SURFLIVE(pipes[i].n, 1)) & ~0xfffu;
			if (live < addr || live >= addr + size)
				break;
			usleep(1000);
		}
	}
}

static void bo_free(struct drm_bo *bo)
{
	struct gem *g = bo->priv;
	if (g->gtt) {
		plane_leave(g->gtt, bo->size);
		gtt_unmap(g->gtt, bo->size);
	}
	gem_free(bo);
	sys_handle_close(bo->memobj);
	free(g);
}

/*
 * A framebuffer's tiling: its buffer's (GEM_SET_TILING, as iris says
 * of a buffer it lays out for the display), as Linux's has it without
 * modifiers; and the unit of its stride, a tile's width.
 */
static uint32_t fb_tiling(const struct drm_fb *fb, uint32_t *unit)
{
	const struct gem *g = fb->bo->priv;
	*unit = g->tiling == I915_TILING_X ? 512 : g->tiling == I915_TILING_Y ? 128 : 64;
	return g->tiling == I915_TILING_X ? PLANE_CTL_TILED_X :
	       g->tiling == I915_TILING_Y ? PLANE_CTL_TILED_Y : 0;
}

/* What the plane can show: from the buffer's start, rows of whole tiles (or 64 bytes). */
static int fb_create(struct drm_fb *fb)
{
	uint32_t unit;
	fb_tiling(fb, &unit);
	if (fb->offset || fb->pitch % unit || fb->pitch > 32768)
		return -EINVAL;
	/* (A buffer the GPU draws, gem.c's, has a GTT address once it may be shown.) */
	if (!gem_gtt(fb->bo))
		return -ENOSPC;
	gem_scanout(fb->bo);
	return 0;
}

/* -------------------------------------------------- the panel's pipe */

static struct drm_mode_modeinfo native;  /* the panel's own mode: its timings */

/*
 * The scaler's initial phase, as Linux's skl_scaler_calc_phase has it
 * for RGB: half a source pixel's step, less half a pixel, in [-0.5,
 * 1.5) (scale: source over window, 16.16).
 */
static uint32_t scaler_phase(uint32_t scale)
{
	int phase = -0x8000 + (int)(scale / 2);
	uint32_t trip = 0;
	if (phase < 0)
		phase += 0x10000;
	else
		trip = 1;
	return ((uint32_t)(phase >> 2) & 0xfffe) | trip;
}

/*
 * The panel's picture made w by h: the whole panel if that is its size,
 * else scaled up by the pipe's first scaler to the largest window of
 * the same shape, in the middle (black around it).  The timings stay
 * the panel's.  It counts at the next vertical blank, with the plane.
 */
static void pipe_picture(struct pipe *p, uint32_t w, uint32_t h)
{
	if (w == p->shown_w && h == p->shown_h)
		return;
	uint32_t pw = native.hdisplay, ph = native.vdisplay;
	wr(PIPESRC(p->n), (w - 1) << 16 | (h - 1));
	if (w == pw && h == ph) {
		wr(PS_CTRL(p->n, 0), 0);
		wr(PS_WIN_POS(p->n, 0), 0);
		wr(PS_WIN_SZ(p->n, 0), 0);
	} else {
		uint32_t ww = pw, wh = ph;
		if ((uint64_t)w * ph > (uint64_t)h * pw)
			wh = (h * pw / w + 1) & ~1u;    /* (wider: bars above and below) */
		else
			ww = (w * ph / h + 1) & ~1u;    /* (narrower: at the sides) */
		uint32_t hscale = (uint32_t)(((uint64_t)w << 16) / ww);
		uint32_t vscale = (uint32_t)(((uint64_t)h << 16) / wh);
		wr(PS_CTRL(p->n, 0), PS_SCALER_EN);
		wr(PS_VPHASE(p->n, 0), scaler_phase(vscale));
		wr(PS_HPHASE(p->n, 0), scaler_phase(hscale));
		wr(PS_WIN_POS(p->n, 0), (pw - ww) / 2 << 16 | (ph - wh) / 2);
		wr(PS_WIN_SZ(p->n, 0), ww << 16 | wh);
	}
	p->shown_w = w;
	p->shown_h = h;
}

/*
 * The panel's modes: its own, then the usual smaller pictures, each on
 * its timings (the clock, the totals, the syncs: what the panel gets
 * is its own mode, so the rate said is the rate it has), scaled.
 */
static void panel_modes(struct drm_connector *c)
{
	static const uint16_t usual[][2] = {
		{ 2560, 1600 }, { 2560, 1440 }, { 1920, 1200 }, { 1920, 1080 }, { 1680, 1050 },
		{ 1600, 1200 }, { 1600, 900 }, { 1440, 900 }, { 1366, 768 }, { 1280, 1024 },
		{ 1280, 800 }, { 1280, 720 }, { 1024, 768 }, { 800, 600 }, { 640, 480 },
	};
	native = c->modes[0];
	c->nmodes = 1;
	for (size_t i = 0; i < sizeof(usual) / sizeof(usual[0]) && c->nmodes < DRM_MAX_MODES; i++) {
		uint32_t w = usual[i][0], h = usual[i][1];
		if (w > native.hdisplay || h > native.vdisplay ||
		    (w == native.hdisplay && h == native.vdisplay))
			continue;
		struct drm_mode_modeinfo *m = &c->modes[c->nmodes++];
		*m = native;
		m->hdisplay = w;
		m->vdisplay = h;
		m->type = DRM_MODE_TYPE_DRIVER;
		snprintf(m->name, sizeof(m->name), "%ux%u", w, h);
	}
}

/* Show the firmware's framebuffer on the panel again, as it was. */
static void plane_firmware(void)
{
	int n = panel->n;
	wr(PIPESRC(n), fw.pipesrc);
	wr(PS_CTRL(n, 0), fw.ps_ctrl);
	wr(PS_WIN_POS(n, 0), fw.ps_win_pos);
	wr(PS_WIN_SZ(n, 0), fw.ps_win_sz);
	panel->shown_w = panel->shown_h = 0;
	wr(PLANE_CTL(n, 1), fw.ctl);
	wr(PLANE_STRIDE(n, 1), fw.stride);
	wr(PLANE_POS(n, 1), fw.pos);
	wr(PLANE_OFFSET(n, 1), fw.offset);
	wr(PLANE_SIZE(n, 1), fw.size);
	wr(PLANE_SURF(n, 1), fw.surf);
}

/* The panel's plane off: the pipe's black, the panel still lit. */
static void plane_dark(void)
{
	wr(PLANE_CTL(panel->n, 1), 0);
	wr(PLANE_SURF(panel->n, 1), 0);         /* (last: it counts) */
}

/* ------------------------------------------------------- the planes */

/* Show fb from (x, y) through p's primary plane, in the mode its CRTC has. */
static void plane_show(struct pipe *p, const struct drm_fb *fb, uint32_t x, uint32_t y)
{
	const struct drm_mode_modeinfo *m = &p->crtc->mode;
	uint32_t ctl = p->panel ? fw.ctl & ~(PLANE_CTL_FORMAT_MASK | PLANE_CTL_RGBX |
					     PLANE_CTL_TILING_MASK | PLANE_CTL_ALPHA_MASK) : 0;
	uint32_t unit, tiling = fb_tiling(fb, &unit);
	wr(PLANE_CTL(p->n, 1), ctl | PLANE_CTL_ENABLE | PLANE_CTL_FORMAT_8888 | tiling);
	wr(PLANE_STRIDE(p->n, 1), fb->pitch / unit);
	wr(PLANE_POS(p->n, 1), 0);
	wr(PLANE_OFFSET(p->n, 1), y << 16 | x);
	wr(PLANE_SIZE(p->n, 1), (uint32_t)(m->vdisplay - 1) << 16 | (m->hdisplay - 1));
	gem_show(fb->bo);
	wr(PLANE_SURF(p->n, 1), ((struct gem *)fb->bo->priv)->gtt);      /* (last: it counts) */
}

/*
 * The cursor's part of the display's buffer: the 8 blocks after the
 * plane's (the firmware gave the panel's cursor none), as Linux gives a
 * cursor on Gen 9; and its watermark for level 0, a line and 7 blocks
 * (it is fetched as soon as that is free).  Levels 1 and up stay off:
 * the memory's deeper sleeps wait for it.  They count from CURBASE's
 * write, as the rest.
 */
static void cursor_buffer(struct pipe *p)
{
	uint32_t plane_end = (rd(PLANE_BUF_CFG(p->n, 1)) >> 16) & 0x3ff;
	wr(CUR_BUF_CFG(p->n), (plane_end + 8) << 16 | (plane_end + 1));
	wr(CUR_WM(p->n, 0), WM_ENABLE | WM_LINES(1) | WM_BLOCKS(7));
	for (int l = 1; l < 8; l++)
		wr(CUR_WM(p->n, l), 0);
	p->ddb_last = plane_end + 8;
}

/*
 * A plane's part of the display's buffer and its watermark for level 0
 * (when to fetch again): two lines' worth of blocks of 512 bytes, or
 * what 5 us of the pixels take if more (the memory's latency, more
 * than its level 0 has).  Levels 1 and up off, as the cursor's.
 */
static void plane_buffer(struct pipe *p, const struct drm_mode_modeinfo *m)
{
	uint32_t per_line = (m->hdisplay * 4 + 511) / 512;
	uint32_t latency = ((uint64_t)m->clock * 5 * 4 + 511999) / 512000;
	uint32_t blocks = (2 * per_line > latency ? 2 * per_line : latency) + 1;
	uint32_t plane_last = p->ddb_last - 8;
	if (blocks > plane_last - p->ddb_first)
		blocks = plane_last - p->ddb_first;
	wr(PLANE_BUF_CFG(p->n, 1), plane_last << 16 | p->ddb_first);
	wr(PLANE_WM(p->n, 1, 0), WM_ENABLE | WM_LINES(2) | WM_BLOCKS(blocks));
	for (int l = 1; l < 8; l++)
		wr(PLANE_WM(p->n, 1, l), 0);
	wr(PLANE_WM_TRANS(p->n, 1), 0);
	wr(CUR_BUF_CFG(p->n), p->ddb_last << 16 | (p->ddb_last - 7));
	wr(CUR_WM(p->n, 0), WM_ENABLE | WM_LINES(1) | WM_BLOCKS(7));
	for (int l = 1; l < 8; l++)
		wr(CUR_WM(p->n, l), 0);
	wr(CUR_WM_TRANS(p->n), 0);
}

/* ------------------------------------------------------- the outputs */

static void blanks_pipe(struct pipe *p, bool on);

/* Light an HDMI or DisplayPort pipe in mode m (its timings). */
static int pipe_light(struct pipe *p, const struct drm_mode_modeinfo *m)
{
	pw2_get();                      /* (its pipe, transcoder and DDI: until it is dark) */
	int err = p->dp ? dp_on(p->n, p->ddi, p->pll, p->lanes, p->link_khz, p->enhanced, m) :
		  hdmi_on(p->n, p->ddi, p->pll, p->port, m);
	if (err < 0) {
		if (p->dp)
			dp_off(p->n, p->ddi, p->pll);
		else
			hdmi_off(p->n, p->ddi, p->pll);
		pw2_put();
		return err;
	}
	plane_buffer(p, m);
	p->lit = true;
	p->sent = *m;
	if (vblank_irqs)
		blanks_pipe(p, true);
	syslog(LOG_INFO, "card0: %s on DDI %c: %ux%u at %u Hz, from pipe %c",
	       p->dp ? "DisplayPort" : "HDMI", 'A' + p->ddi,
	       m->hdisplay, m->vdisplay, m->vrefresh, 'A' + p->n);
	return 0;
}

/* An HDMI or DisplayPort pipe off: its planes, then the rest. */
static void pipe_dark(struct pipe *p)
{
	if (!p->lit)
		return;
	if (vblank_irqs)
		blanks_pipe(p, false);
	wr(PLANE_CTL(p->n, 1), 0);
	wr(PLANE_SURF(p->n, 1), 0);
	wr(CURCNTR(p->n), 0);
	wr(CURBASE(p->n), 0);
	usleep(20000);                          /* (a frame: they are off) */
	if (p->dp)
		dp_off(p->n, p->ddi, p->pll);
	else
		hdmi_off(p->n, p->ddi, p->pll);
	p->lit = false;
	p->cursor_base = 0;
	pw2_put();
}

/*
 * The most a DisplayPort link carries, as pixels' clock (24 bits each,
 * 8 of 10 of the link's bits); and no more than the display's clock
 * (CDCLK, which the firmware set) takes, with room, as HDMI's.
 */
static uint32_t dp_max_khz(const struct pipe *p)
{
	uint32_t link = (uint32_t)((uint64_t)p->link_khz * p->lanes * 8 / 24);
	return link < HDMI_MAX_KHZ ? link : HDMI_MAX_KHZ;
}

static bool same_timings(const struct drm_mode_modeinfo *a, const struct drm_mode_modeinfo *b)
{
	return a->clock == b->clock && a->hdisplay == b->hdisplay && a->vdisplay == b->vdisplay &&
	       a->htotal == b->htotal && a->vtotal == b->vtotal &&
	       a->hsync_start == b->hsync_start && a->hsync_end == b->hsync_end &&
	       a->vsync_start == b->vsync_start && a->vsync_end == b->vsync_end &&
	       a->flags == b->flags;
}

static int crtc_set(struct pipe *p, struct drm_crtc *c, struct drm_fb *fb, uint32_t x,
		    uint32_t y, const struct drm_mode_modeinfo *mode)
{
	p->flip = NULL;                 /* (a flip put off is not shown) */
	if (!fb) {
		if (p->panel)
			plane_dark();
		else
			pipe_dark(p);
		return 0;
	}
	if (p->panel) {
		/*
		 * The panel's timings, a picture no bigger than it (the
		 * panel's modes, or any like them), 8 by 8 at least (the
		 * scaler's least).
		 */
		const struct drm_mode_modeinfo *m = &native;
		if (mode->htotal != m->htotal || mode->vtotal != m->vtotal ||
		    mode->clock != m->clock || mode->hdisplay > m->hdisplay ||
		    mode->vdisplay > m->vdisplay || mode->hdisplay < 8 || mode->vdisplay < 8)
			return -EINVAL;
		c->mode = *mode;        /* (libdrmsrv sets it too, after) */
		pipe_picture(p, mode->hdisplay, mode->vdisplay);
		plane_show(p, fb, x, y);
		return 0;
	}
	/* HDMI, DisplayPort: any mode it can send, the display's or not. */
	if (mode->clock > (p->dp ? dp_max_khz(p) : HDMI_MAX_KHZ) || mode->clock < 25000 ||
	    mode->hdisplay > 4096 ||
	    mode->vdisplay > 4096 || mode->htotal <= mode->hdisplay ||
	    mode->vtotal <= mode->vdisplay || (mode->flags & DRM_MODE_FLAG_INTERLACE))
		return -EINVAL;
	if (p->lit && !same_timings(&p->sent, mode))
		pipe_dark(p);
	int err = p->lit ? 0 : pipe_light(p, mode);
	if (err < 0)
		return err;
	c->mode = *mode;
	plane_show(p, fb, x, y);
	return 0;
}

static int set_crtc(struct drm_crtc *c, struct drm_fb *fb, uint32_t x, uint32_t y,
		    const struct drm_mode_modeinfo *mode, struct drm_connector *connector)
{
	(void)connector;
	dc_off_get();                   /* (a mode set: as Linux's MODESET domain) */
	int err = crtc_set(c->priv, c, fb, x, y, mode);
	dc_off_put();
	return err;
}

/* The GPU is still drawing in fb: a request that uses its buffer is not done. */
static bool drawing(const struct drm_fb *fb)
{
	const struct gem *g = fb->bo->priv;
	return g->seqno && !engine_done(g->seqno);
}

/*
 * A flip waits for what the GPU draws in the buffer (as Linux's waits
 * for its fences): shown from notify once the engine is done with it
 * (flips_due).
 */
static int page_flip(struct drm_crtc *c, struct drm_fb *fb)
{
	struct pipe *p = c->priv;
	if (drawing(fb)) {
		p->flip = fb;
		return DRM_FLIP_LATER;
	}
	p->flip = NULL;
	plane_show(p, fb, c->x, c->y);
	return 0;
}

static void flips_due(void)
{
	for (unsigned i = 0; i < npipes; i++) {
		struct pipe *p = &pipes[i];
		if (!p->flip || drawing(p->flip))
			continue;
		plane_show(p, p->flip, p->crtc->x, p->crtc->y);
		p->flip = NULL;
		drm_flip_shown(p->crtc);
	}
}

/*
 * What is drawn is in memory at once in a dumb buffer (write-combining);
 * a buffer the GPU draws (gem.c) has its lines written back.
 */
static int dirty(struct drm_fb *fb, const struct drm_clip_rect *clips, unsigned n)
{
	(void)clips;
	(void)n;
	gem_flush(fb->bo);
	return 0;
}

/* -------------------------------------------------------- the cursor */

/* (Each pipe's: two images of 64 by 64, ARGB8888, one made while the other is shown.) */
static void cursor_arm(struct pipe *p)
{
	wr(CURCNTR(p->n), p->cursor_base ? CURCNTR_64_ARGB : 0);
	wr(CURBASE(p->n), p->cursor_base ? p->cursor_base : p->cursor_gtt);     /* (last: it counts) */
}

static int cursor_set(struct drm_crtc *c, struct drm_bo *bo, uint32_t w, uint32_t h,
		      int32_t hot_x, int32_t hot_y)
{
	struct pipe *p = c->priv;
	(void)hot_x;
	(void)hot_y;
	if (!bo) {
		p->cursor_base = 0;
		cursor_arm(p);
		return 0;
	}
	uint32_t *img = p->cursor_pixels + p->cursor_next * CURSOR_SIZE * CURSOR_SIZE;
	memset(img, 0, CURSOR_BYTES);
	for (uint32_t y = 0; y < h; y++) {
		long err = sys_memobj_read(bo->memobj, (uint64_t)y * bo->pitch,
					   img + y * CURSOR_SIZE, w * 4);
		if (err < 0)
			return err;
	}
	/* (The image's write-combined stores out before CURBASE's, which may pass them.) */
	__builtin_ia32_sfence();
	p->cursor_base = p->cursor_gtt + p->cursor_next * CURSOR_BYTES;
	p->cursor_next ^= 1;
	cursor_arm(p);
	return 0;
}

/* (CURPOS has each as a sign and a magnitude.) */
static int cursor_move(struct drm_crtc *c, int32_t x, int32_t y)
{
	struct pipe *p = c->priv;
	uint32_t ypos = y < 0 ? 1u << 15 | (uint32_t)(-y & 0xfff) : (uint32_t)(y & 0xfff);
	uint32_t xpos = x < 0 ? 1u << 15 | (uint32_t)(-x & 0xfff) : (uint32_t)(x & 0xfff);
	wr(CURPOS(p->n), ypos << 16 | xpos);
	cursor_arm(p);
	return 0;
}

/* --------------------------------------------- the vertical blanks */

static int irq_ep = -1;
static volatile bool replug;            /* an HDMI port's live state changed */

/*
 * The pipes' interrupts: the master switch off while their causes are
 * cleared, so that the next is a new message (MSI).
 */
/*
 * The pipe's display buffer ran dry: a plane's or the cursor's pixels
 * came from memory too late, and what it showed was wrong for a moment.
 * Said in the log, the first and then at most every 10 s (with how many
 * since), as they may come each frame.
 */
static void underrun(struct pipe *p, uint64_t now)
{
	p->underruns++;
	if (p->underrun_said && now - p->underrun_said < 10000000000ull)
		return;
	syslog(LOG_WARNING, "card0: pipe %c: FIFO underrun (%u)", 'A' + p->n, p->underruns);
	p->underrun_said = now;
	p->underruns = 0;
}

static void interrupts(void *arg)
{
	(void)arg;
	for (;;) {
		struct ipc_msg m = { 0 };
		if (ipc_recv(irq_ep, &m) < 0)
			continue;
		uint64_t now = sys_clock();
		bool any = false;
		uint32_t master = rd(MASTER_IRQ);
		wr(MASTER_IRQ, 0);
		for (unsigned i = 0; i < npipes; i++) {
			/* (Only those it names: a pipe's registers may have no power.) */
			if (!(master & MASTER_IRQ_PIPE(pipes[i].n)))
				continue;
			uint32_t iir = rd(DE_PIPE_IIR(pipes[i].n));
			wr(DE_PIPE_IIR(pipes[i].n), iir);
			if (iir & DE_PIPE_UNDERRUN)
				underrun(&pipes[i], now);
			if (iir & DE_PIPE_VBLANK) {
				__atomic_store_n(&pipes[i].blank_at, now, __ATOMIC_RELAXED);
				__atomic_add_fetch(&pipes[i].blanks, 1, __ATOMIC_RELEASE);
				any = true;
			}
		}
		uint32_t gt = rd(GT_IIR(0));
		if (gt) {
			wr(GT_IIR(0), gt);
			any = true;
		}
		wr(MASTER_IRQ, MASTER_IRQ_ENABLE);
		if (any)
			drm_notify();
	}
}

/*
 * The PCH's ports' live state, looked at twice a second (HDMI's hotplug
 * interrupts would do as well, with the PCH's interrupt routed too): a
 * change has the serving thread look at the display (detect); and
 * again, for 5 s, while a display plugged in has not answered (one
 * takes a moment to, after its plug).
 */
static void hotplug_watch(void *arg)
{
	(void)arg;
	for (;;) {
		usleep(500000);
		uint32_t isr = rd(SDEISR);
		for (unsigned i = 0; i < npipes; i++) {
			struct pipe *p = &pipes[i];
			if (p->panel || p->ddi < 1)
				continue;
			bool live = isr & SDE_PORT_HOTPLUG(p->ddi);
			bool again = live && p->tries && !p->conn->connected;
			if (live != p->live)
				p->tries = live ? 10 : 0;
			else if (again)
				p->tries--;
			if (live != p->live || again) {
				p->live = live;
				replug = true;
				drm_notify();
			}
		}
	}
}

static void detect(void);

static void notify(void)
{
	engine_retire();
	power_tick();
	for (unsigned i = 0; i < npipes; i++) {
		unsigned n = __atomic_exchange_n(&pipes[i].blanks, 0, __ATOMIC_ACQUIRE);
		uint64_t at = __atomic_load_n(&pipes[i].blank_at, __ATOMIC_RELAXED);
		while (n-- > 0)
			drm_vblank(pipes[i].crtc, at);
	}
	flips_due();                    /* (after the blanks that came before) */
	if (replug) {
		replug = false;
		detect();
		drm_hotplug();
	}
}

/* A pipe's vertical blank interrupts on or off. */
static void blanks_pipe(struct pipe *p, bool on)
{
	wr(MASTER_IRQ, 0);
	wr(DE_PIPE_IMR(p->n), ~0u);
	wr(DE_PIPE_IER(p->n), on ? DE_PIPE_VBLANK | DE_PIPE_UNDERRUN : 0);
	wr(DE_PIPE_IIR(p->n), ~0u);
	wr(DE_PIPE_IIR(p->n), ~0u);     /* (it may hold two: Intel's advice) */
	if (on)
		wr(DE_PIPE_IMR(p->n), ~(DE_PIPE_VBLANK | DE_PIPE_UNDERRUN));
	wr(MASTER_IRQ, MASTER_IRQ_ENABLE);
}

/* The panel's vertical blanks, by MSI: true if one came within 100 ms. */
static bool blanks_on(void)
{
	if ((irq_ep = sys_endpoint_create()) < 0 || pci_enable_msi(&i915_dev, irq_ep, 1) < 0)
		return false;
	blanks_pipe(panel, true);
	struct ipc_msg m = { 0 };
	if (ipc_recv_until(irq_ep, sys_clock() + 100000000, &m) < 0)
		return false;
	/* (As the thread does for each.) */
	wr(MASTER_IRQ, 0);
	wr(DE_PIPE_IIR(panel->n), rd(DE_PIPE_IIR(panel->n)));
	wr(MASTER_IRQ, MASTER_IRQ_ENABLE);
	return true;
}

static void blanks_off(void)
{
	for (unsigned i = 0; i < npipes; i++)
		if (pipes[i].panel || pipes[i].lit)     /* (the others may have no power) */
			blanks_pipe(&pipes[i], false);
	wr(MASTER_IRQ, 0);
}

/* ----------------------------------------------------- the panel's mode */

/* DisplayPort's link rates, by DPLL_CTRL1's codes: the port's clock, in kHz. */
static const uint32_t link_rates[8] = { 540000, 270000, 162000, 324000, 216000, 432000 };

/*
 * The mode the firmware set on the eDP transcoder: its timings, and its
 * pixel clock, which is the link's times the link M/N (DisplayPort's
 * ratio of pixels to the link's symbols).
 */
static void edp_mode(struct drm_mode_modeinfo *m)
{
	const uint32_t t = TRANS_EDP - HTOTAL(0);       /* (its registers are as pipe A's, there) */
	uint32_t h = rd(HTOTAL(0) + t), hs = rd(HSYNC(0) + t);
	uint32_t v = rd(VTOTAL(0) + t), vs = rd(VSYNC(0) + t);
	uint32_t ddi = rd(TRANS_DDI_FUNC_CTL_EDP), port = DDI_FUNC_PORT(ddi);
	uint32_t pll = DPLL_CTRL2_PLL(rd(DPLL_CTRL2), port);
	uint64_t link = link_rates[DPLL_CTRL1_LINK_RATE(rd(DPLL_CTRL1), pll)];
	uint32_t lm = rd(LINK_M(0) + t) & 0xffffff, ln = rd(LINK_N(0) + t) & 0xffffff;

	memset(m, 0, sizeof(*m));
	m->hdisplay = (h & 0x1fff) + 1;
	m->htotal = ((h >> 16) & 0x1fff) + 1;
	m->hsync_start = (hs & 0x1fff) + 1;
	m->hsync_end = ((hs >> 16) & 0x1fff) + 1;
	m->vdisplay = (v & 0x1fff) + 1;
	m->vtotal = ((v >> 16) & 0x1fff) + 1;
	m->vsync_start = (vs & 0x1fff) + 1;
	m->vsync_end = ((vs >> 16) & 0x1fff) + 1;
	m->clock = ln && link ? (uint32_t)(link * lm / ln) : 0;
	if (!m->clock)          /* (not as we know it: say 60 Hz) */
		m->clock = (uint32_t)((uint64_t)m->htotal * m->vtotal * 60 / 1000);
	uint64_t frame = (uint64_t)m->htotal * m->vtotal;
	m->vrefresh = (uint32_t)(((uint64_t)m->clock * 1000 + frame / 2) / frame);
	m->flags = (ddi & DDI_FUNC_PHSYNC ? DRM_MODE_FLAG_PHSYNC : DRM_MODE_FLAG_NHSYNC) |
		   (ddi & DDI_FUNC_PVSYNC ? DRM_MODE_FLAG_PVSYNC : DRM_MODE_FLAG_NVSYNC);
	m->type = DRM_MODE_TYPE_PREFERRED | DRM_MODE_TYPE_DRIVER;
	snprintf(m->name, sizeof(m->name), "%ux%u", m->hdisplay, m->vdisplay);
}

/*
 * The panel's EDID, over its port's AUX channel: its size, and its
 * "EDID" property.  Of its modes, the one the panel is in, as the EDID
 * has it (the clock to 10 kHz, which the link's M/N gives roughly):
 * its others would need the link set again; if it has none like it,
 * the firmware's.
 */
static void panel_edid(struct drm_connector *c, int port)
{
	uint8_t edid[256];
	struct drm_mode_modeinfo fwmode = c->modes[0];
	int n = dp_edid(port, edid, sizeof(edid));
	if (n < 128 || drm_connector_edid(c, edid, n) < 0) {
		syslog(LOG_WARNING, "card0: the panel's EDID: %s", n < 0 ? strerror(-n) :
		       "not one");
		return;
	}
	for (unsigned i = 0; i < c->nmodes; i++) {
		const struct drm_mode_modeinfo *m = &c->modes[i];
		if (m->hdisplay == fwmode.hdisplay && m->vdisplay == fwmode.vdisplay &&
		    m->htotal == fwmode.htotal && m->vtotal == fwmode.vtotal &&
		    m->clock * 200 / fwmode.clock >= 199 && m->clock * 200 / fwmode.clock <= 201) {
			fwmode = *m;
			break;
		}
	}
	fwmode.type |= DRM_MODE_TYPE_PREFERRED;
	c->modes[0] = fwmode;
	c->nmodes = 1;
}

/*
 * The panel's backlight: the PCH's PWM, as the firmware set it up (its
 * period, in the PCH's clock's ticks), its duty the brightness.  The
 * dimmest is a tick on, not off: a panel's backlight off is black.
 */
static int backlight(struct drm_connector *c, bool set, uint32_t *level, uint32_t *max)
{
	if (c != panel->conn)
		return -ENODEV;
	uint32_t ctl2 = rd(BLC_PWM_PCH_CTL2), period = ctl2 >> 16;
	if (!(rd(BLC_PWM_PCH_CTL1) & BLC_PWM_PCH_ENABLE) || period < 2)
		return -ENODEV;
	if (set) {
		uint32_t duty = *level > period - 1 ? period : *level + 1;
		wr(BLC_PWM_PCH_CTL2, period << 16 | duty);
		ctl2 = rd(BLC_PWM_PCH_CTL2);
	}
	*max = period - 1;
	*level = (ctl2 & 0xffff) ? (ctl2 & 0xffff) - 1 : 0;
	return 0;
}

/* ------------------------------------------------------ HDMI's displays */

/*
 * Look at an HDMI port's display: its EDID, over DDC (GMBUS), says it
 * is there, and its modes, those we can send.  None: not connected.
 * Only if one is plugged in (its hotplug line, live): DDC pins with
 * nothing on them may hold a read up until it times out, which leaves
 * GMBUS stuck, for every port's, until the display's power changes.
 */
static void hdmi_detect(struct pipe *p)
{
	uint8_t edid[256];
	struct drm_connector *c = p->conn;
	int n = !p->live ? -ENXIO : p->port && p->port->ddc_pin ?
		hdmi_edid(p->port->ddc_pin, edid, sizeof(edid)) : -ENODEV;
	bool was = c->connected;
	c->connected = n >= 128 && drm_connector_edid(c, edid, n) == 0;
	if (!c->connected) {
		drm_connector_edid(c, NULL, 0);
		c->nmodes = 0;
		c->mm_width = c->mm_height = 0;
	}
	unsigned k = 0;
	for (unsigned i = 0; i < c->nmodes; i++)
		if (c->modes[i].clock <= HDMI_MAX_KHZ)
			c->modes[k++] = c->modes[i];
	c->nmodes = k;
	if (c->connected && !c->nmodes)
		drm_connector_modes(c, 1024, 768);      /* (none it can be sent: VESA's least) */
	if (c->connected != was)
		syslog(LOG_INFO, "card0: HDMI on DDI %c: %s", 'A' + p->ddi,
		       c->connected ? "a display" : "no display");
}

/*
 * Look at a DisplayPort port's display: its DPCD (the link it can
 * take) and its EDID, over the AUX channel, if one is plugged in.
 */
static void dp_detect(struct pipe *p)
{
	uint8_t edid[256];
	struct drm_connector *c = p->conn;
	bool was = c->connected;
	pw2_get();                      /* (its AUX: for all of it, not each transfer) */
	int n = !p->live ? -ENXIO : dp_caps(p->ddi, &p->lanes, &p->link_khz, &p->enhanced);
	if (n == 0)
		n = dp_edid(p->ddi, edid, sizeof(edid));
	pw2_put();
	c->connected = n >= 128 && drm_connector_edid(c, edid, n) == 0;
	if (!c->connected) {
		drm_connector_edid(c, NULL, 0);
		c->nmodes = 0;
		c->mm_width = c->mm_height = 0;
	}
	unsigned k = 0;
	for (unsigned i = 0; i < c->nmodes; i++)
		if (c->modes[i].clock <= dp_max_khz(p))
			c->modes[k++] = c->modes[i];
	c->nmodes = k;
	if (c->connected && !c->nmodes)
		drm_connector_modes(c, 1024, 768);
	if (c->connected != was)
		syslog(LOG_INFO, "card0: DisplayPort on DDI %c: %s", 'A' + p->ddi,
		       c->connected ? "a display" : "no display");
}

static void detect(void)
{
	for (unsigned i = 0; i < npipes; i++) {
		if (pipes[i].panel)
			continue;
		if (pipes[i].dp)
			dp_detect(&pipes[i]);
		else
			hdmi_detect(&pipes[i]);
	}
}

/* ------------------------------------------------------------- serving */

/* Told to end: HDMI off, the firmware's framebuffer on the panel (the console's), and out. */
static void ended(int sig)
{
	(void)sig;
	blanks_off();
	engine_stop();
	dc_off_get();
	for (unsigned i = 0; i < npipes; i++) {
		pipes[i].cursor_base = 0;
		if (pipes[i].panel)
			cursor_arm(&pipes[i]);
		else
			pipe_dark(&pipes[i]);
	}
	plane_firmware();
	/* (Before our memory goes with us: the firmware's surface shown.) */
	for (int i = 0; i < 100 && (rd(PLANE_SURFLIVE(panel->n, 1)) & ~0xfffu) != (fw.surf & ~0xfffu); i++)
		usleep(1000);
	power_stop();
	_exit(0);
}

static struct drm_inix_pciinfo pciinfo;     /* (serve) */

static struct drm_driver driver = {
	.name = "i915", .desc = "Intel Graphics", .date = "0",
	.major = 1, .minor = 6, .patchlevel = 0,        /* (Linux's: Mesa looks for i915) */
	.pci = &pciinfo,
	.max_width = 8192, .max_height = 4096,  /* (a plane's most) */
	.dumb_create = dumb_create,
	.bo_free = bo_free,
	.fb_create = fb_create,
	.set_crtc = set_crtc,
	.dirty = dirty,
	.page_flip = page_flip,
	.vblank_irq = true,
	.cursor_width = CURSOR_SIZE, .cursor_height = CURSOR_SIZE,
	.cursor_set = cursor_set,
	.cursor_move = cursor_move,
	.backlight = backlight,
	.detect = detect,
	.notify = notify,
	.open = exec_open,
	.close = exec_close,
	.bo_close = exec_bo_close,
};

/* Linux's i915 requests, as each part serves them, as one table (serve). */
static struct drm_driver_ioctl ioctls[64];

static void add_ioctls(const struct drm_driver_ioctl *t, unsigned n)
{
	for (unsigned i = 0; i < n && driver.nioctls < sizeof(ioctls) / sizeof(ioctls[0]); i++)
		ioctls[driver.nioctls++] = t[i];
	driver.ioctls = ioctls;
}

int i915_attach(bool loud)
{
	bool found = false;
	/* The display controller of Intel's (the first, as there is only one). */
	while (!found && pci_find_class(0x03, -1, -1, &i915_dev)) {
		if (i915_dev.vendor == 0x8086 && i915_platform(i915_dev.device))
			found = true;
		else
			pci_release(&i915_dev);
	}
	if (!found) {
		if (loud)
			printf("i915: no Intel graphics of Gen 9 to drive "
			       "(or none we may: root, an IOMMU)\n");
		return -1;
	}
	if (!(i915_regs = pci_map_bar(&i915_dev, 0, MAP_UNCACHED, &i915_regs_size))) {
		if (loud)
			printf("i915: cannot map the registers\n");
		else
			syslog(LOG_ERR, "card0: cannot map the registers");
		pci_release(&i915_dev);
		return -1;
	}
	return 0;
}

static bool pipe_used(int n)
{
	for (unsigned i = 0; i < npipes; i++)
		if (pipes[i].n == n)
			return true;
	return false;
}

/* A pipe's CRTC, encoder and connector, and its cursor's images: NULL if no memory. */
static struct pipe *pipe_add(int n, uint32_t encoder, uint32_t connector)
{
	struct pipe *p = &pipes[npipes];
	struct drm_crtc *c = drm_add_crtc();
	struct drm_encoder *e = c ? drm_add_encoder(encoder, c) : NULL;
	struct drm_connector *conn = e ? drm_add_connector(connector, e) : NULL;
	long h = conn && i915_dma_res >= 0 ? sys_memobj_create_wc(2 * CURSOR_BYTES, i915_dma_res) : -ENOMEM;
	long va = h >= 0 ? sys_vm_map_obj(h, 0, 2 * CURSOR_BYTES, PROT_READ | PROT_WRITE) : h;
	if (va < 0 || !(p->cursor_gtt = gtt_map(h, 2 * CURSOR_BYTES))) {
		syslog(LOG_ERR, "card0: cannot set the device up: %s",
		       strerror(va < 0 ? (int)-va : ENOMEM));
		return NULL;
	}
	p->n = n;
	p->crtc = c;
	p->conn = conn;
	p->cursor_pixels = (uint32_t *)va;
	c->priv = p;
	npipes++;
	return p;
}

/* Serve the panel, as the firmware lit it, and the HDMI ports the VBT says the board has. */
static int serve(void)
{
	openlog("i915", 0, LOG_KERN);
	if (i915_attach(false) < 0)
		return 0;               /* (nothing to drive) */
	int pn = i915_edp_pipe();
	uint32_t ctl = pn >= 0 ? rd(PLANE_CTL(pn, 1)) : 0;
	if (!(ctl & PLANE_CTL_ENABLE)) {
		syslog(LOG_ERR, "card0: the firmware lit no built-in panel: other outputs are "
		       "not driven without one yet");
		return 1;
	}
	fw.ctl = ctl;
	fw.stride = rd(PLANE_STRIDE(pn, 1));
	fw.pos = rd(PLANE_POS(pn, 1));
	fw.size = rd(PLANE_SIZE(pn, 1));
	fw.offset = rd(PLANE_OFFSET(pn, 1));
	fw.surf = rd(PLANE_SURF(pn, 1));
	fw.pipesrc = rd(PIPESRC(pn));
	fw.ps_ctrl = rd(PS_CTRL(pn, 0));
	fw.ps_win_pos = rd(PS_WIN_POS(pn, 0));
	fw.ps_win_sz = rd(PS_WIN_SZ(pn, 0));

	uint64_t stolen, gtt_size;
	uint32_t stolen_base;
	i915_stolen(&stolen_base, &stolen, &gtt_size);
	uint64_t space = gtt_size / 8 * 4096;   /* (what the GTT's entries reach) */
	i915_gtt_size = space;
	if (space > GTT_MAX_PIECES * GTT_PIECE)
		space = GTT_MAX_PIECES * GTT_PIECE;
	gtt_pieces = space > GTT_START ? (space - GTT_START) / GTT_PIECE : 0;
	static uint8_t vbt_buf[60 * 1024];
	long vlen = pci_vbt(&i915_dev, vbt_buf, sizeof(vbt_buf));
	if (vlen < 0 || vbt_parse(vbt_buf, vlen, &vbt) < 0)
		syslog(LOG_WARNING, "card0: no VBT (the board's wiring): %s; only the panel",
		       vlen < 0 ? strerror(-vlen) : "not one");
	for (unsigned i = 0; i < vbt.nports; i++) {
		char s[96];
		vbt_port_string(&vbt.ports[i], s, sizeof(s));
		syslog(LOG_INFO, "card0: %s", s);
	}
	pci_write16(&i915_dev, PCI_COMMAND,
		    pci_read16(&i915_dev, PCI_COMMAND) | PCI_CMD_MEMORY | PCI_CMD_MASTER);
	i915_dma_res = pci_dma_resource(&i915_dev);

	/* The scratch page. */
	long s = i915_dma_res >= 0 ? sys_memobj_create_wc(4096, i915_dma_res) : -ENOMEM;
	if (s < 0 || sys_memobj_pages(s, 0, &scratch, 1, i915_dma_res) != 1) {
		syslog(LOG_ERR, "card0: cannot set the device up: %s",
		       strerror(s < 0 ? (int)-s : ENOMEM));
		return 1;
	}
	gtt_init();
	power_init();
	engine_init();

	/* The panel, on the firmware's pipe. */
	if (!(panel = pipe_add(pn, DRM_MODE_ENCODER_TMDS, DRM_MODE_CONNECTOR_eDP)))
		return 1;
	panel->panel = true;
	panel->lit = true;
	panel->ddi = DDI_FUNC_PORT(rd(TRANS_DDI_FUNC_CTL_EDP));
	panel->ddb_first = rd(PLANE_BUF_CFG(pn, 1)) & 0x3ff;
	cursor_buffer(panel);
	struct drm_connector *conn = panel->conn;
	conn->connected = true;
	edp_mode(&conn->modes[0]);
	conn->nmodes = 1;
	panel_edid(conn, panel->ddi);
	panel_modes(conn);
	panel->sent = native;

	/*
	 * Each other port on a pipe of its own, with a DPLL (1, 2: the panel
	 * has 0), and a part of what is left of the display's buffer: a
	 * DisplayPort one if it has an AUX channel (a USB-C port's is so),
	 * else HDMI.  (DisplayPort's dual mode, HDMI through a passive
	 * adapter, is not done.)
	 */
	uint32_t pll_used = 1u << DPLL_CTRL2_PLL(rd(DPLL_CTRL2), panel->ddi);
	uint32_t first = panel->ddb_last + 1, each = (DDB_BLOCKS - first) / (NPIPES - 1);
	for (unsigned k = 0; k < 2 * vbt.nports && npipes < NPIPES; k++) {
		/* (DisplayPort's first, then HDMI's: as tried on a laptop.) */
		const struct vbt_port *vp = &vbt.ports[k % vbt.nports];
		bool dp = vp->dp && vp->aux;
		if (dp != (k < vbt.nports))
			continue;
		if (vp->edp || !(vp->hdmi || dp) || vp->ddi == panel->ddi || vp->ddi < 1 ||
		    vp->ddi > 3)
			continue;
		int n = 0, pll = 1;
		while (pipe_used(n))
			n++;
		while (pll_used & (1u << pll))
			pll++;
		struct pipe *p = dp ? pipe_add(n, DRM_MODE_ENCODER_TMDS, DRM_MODE_CONNECTOR_DisplayPort) :
				 pipe_add(n, DRM_MODE_ENCODER_TMDS, DRM_MODE_CONNECTOR_HDMIA);
		if (!p)
			return 1;
		p->dp = dp;
		p->ddi = vp->ddi;
		p->pll = pll;
		p->port = vp;
		pll_used |= 1u << pll;
		p->ddb_first = first + (npipes - 2) * each;
		p->ddb_last = p->ddb_first + each - 1;
		p->live = rd(SDEISR) & SDE_PORT_HOTPLUG(p->ddi);
		if (dp)
			dp_detect(p);
		else
			hdmi_detect(p);
	}

	pciinfo = (struct drm_inix_pciinfo){
		.bus = i915_dev.bus, .dev = i915_dev.dev, .func = i915_dev.fn,
		.revision_id = pci_read8(&i915_dev, 0x08),
		.vendor_id = i915_dev.vendor, .device_id = i915_dev.device,
		.subvendor_id = pci_read16(&i915_dev, 0x2c),
		.subdevice_id = pci_read16(&i915_dev, 0x2e),
	};

	struct sigaction sa = { .sa_handler = ended };
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	vblank_irqs = blanks_on() && thread_create(interrupts, NULL, 16384) >= 0;
	if (!vblank_irqs) {
		blanks_off();
		driver.vblank_irq = false;      /* (kept by the clock, then) */
	}
	if (npipes > 1 && thread_create(hotplug_watch, NULL, 16384) < 0)
		syslog(LOG_WARNING, "card0: displays plugged in later are not seen");
	syslog(LOG_INFO, "card0: %s, %s: eDP %ux%u at %u Hz, from pipe %c%s",
	       i915_name(i915_dev.device), i915_platform(i915_dev.device), native.hdisplay,
	       native.vdisplay, native.vrefresh, 'A' + pn,
	       vblank_irqs ? "" : " (no vertical blank interrupts)");
	engine_irqs(vblank_irqs);
	power_ready();
	add_ioctls(i915_gem_ioctls, i915_gem_nioctls);
	add_ioctls(i915_exec_ioctls, i915_exec_nioctls);
	drm_serve(&driver);
}

/*
 * i915 -m dir: the driver started, as init starts it (with no
 * descriptors: it logs), and mounted at dir.  (A root login's mounts
 * are its session's: sudo i915 -m /dev/dri, for the system's.)
 */
static int mount_at(const char *dir)
{
	static const struct spawn_fd none[] = { { .fd = 0 }, { .fd = 1 }, { .fd = 2 } };
	struct spawn_opts o = { .fds = none, .nfds = 3 };
	int fs, proc = spawnv_server("/sbin/i915", (char *[]){ "i915", NULL }, &o, &fs);
	if (proc < 0) {
		fprintf(stderr, "i915: cannot start /sbin/i915: %s\n",
			proc == -ECHILD ? "it exited (see the log)" : strerror(-proc));
		return 1;
	}
	sys_handle_close(proc);
	int r = vfs_mount(dir, fs, "i915");
	sys_handle_close(fs);
	if (r < 0) {
		fprintf(stderr, "i915: %s: %s\n", dir, strerror(-r));
		return 1;
	}
	return 0;
}

int main(int argc, char **argv)
{
	if (argc == 3 && strcmp(argv[1], "-m") == 0)
		return mount_at(argv[2]);
	if (argc == 2 && strcmp(argv[1], "-i") == 0) {
		if (i915_attach(true) < 0)
			return 1;
		i915_info();
		pci_release(&i915_dev);
		return 0;
	}
	if (argc != 1) {
		fprintf(stderr, "usage: i915 [-i | -m dir]\n");
		return 2;
	}
	return serve();
}
