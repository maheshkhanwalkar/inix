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
 * through the pipe's primary plane (info.c).  The driver keeps that
 * mode, the one it offers, and shows buffers of its own through the
 * plane instead; setting modes, other outputs and the GPU's own
 * engines (3D) are not done yet.
 *
 * Buffers are DMA memory objects, write-combining (MEMOBJ_WC: the
 * display does not look in the CPUs' caches), each at an address of the
 * global GTT, whose entries are its pages' addresses (as the IOMMU has
 * them, which are the physical ones).  The firmware's own entries are
 * left as they are: ours are above the aperture's 256 MiB.  A plane's
 * registers count from the next vertical blank after its surface's is
 * written (PLANE_SURF), and the pipe interrupts at each (by MSI), for
 * the flips' events.  Shown nothing (no master, or it went), the
 * plane shows the firmware's framebuffer again, which is the console's
 * screen until init gives it the card; so too when we are told to end.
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

static int dma_res;                     /* our PCI function's device resource */
static struct vbt vbt;                  /* the board's wiring */
static int panel = -1;                  /* the pipe feeding the panel */
static struct drm_crtc *crtc;

/* The firmware's plane, as it left it: shown again when we show nothing. */
static struct {
	uint32_t ctl, stride, pos, size, offset, surf;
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
static uint32_t gtt_map(int h, uint64_t size)
{
	uint32_t n = (size + GTT_PIECE - 1) / GTT_PIECE, first;
	for (first = 0; first + n <= gtt_pieces; first++)
		if (gtt_free(first, n))
			break;
	if (first + n > gtt_pieces)
		return 0;
	size_t npages = size / 4096;
	uint64_t *pages = malloc(npages * sizeof(*pages));
	if (!pages || sys_memobj_pages(h, 0, pages, npages, dma_res) != (long)npages) {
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
static void gtt_unmap(uint32_t addr, uint64_t size)
{
	volatile uint64_t *e = i915_gtt() + addr / 4096;
	for (size_t i = 0; i < size / 4096; i++)
		e[i] = scratch | GTT_PRESENT;
	wr(GFX_FLSH_CNTL, 1);
	gtt_mark((addr - GTT_START) / GTT_PIECE, (size + GTT_PIECE - 1) / GTT_PIECE, false);
}

/* ------------------------------------------------------ the buffers */

struct gem {
	uint32_t gtt;                   /* its address in the GTT */
};

static int dumb_create(struct drm_bo *bo)
{
	/* (A linear plane's stride is in 64 bytes.) */
	bo->pitch = (bo->width * 4 + 63) & ~63u;
	bo->size = ((uint64_t)bo->pitch * bo->height + 4095) & ~4095ull;
	struct gem *g = calloc(1, sizeof(*g));
	long h = g ? sys_memobj_create_wc(bo->size, dma_res) : -ENOMEM;
	if (h < 0) {
		free(g);
		return h;
	}
	if (!(g->gtt = gtt_map(h, bo->size))) {
		sys_handle_close(h);
		free(g);
		return -ENOMEM;
	}
	bo->memobj = h;
	bo->priv = g;
	return 0;
}

/*
 * Wait (at most 100 ms: a few frames) until the plane does not show
 * [addr, addr + size): a surface written counts from the next vertical
 * blank, and until then the plane shows the one before.
 */
static void plane_leave(uint32_t addr, uint64_t size)
{
	for (int i = 0; i < 100; i++) {
		uint32_t live = rd(PLANE_SURFLIVE(panel, 1)) & ~0xfffu;
		if (live < addr || live >= addr + size)
			return;
		usleep(1000);
	}
}

static void bo_free(struct drm_bo *bo)
{
	struct gem *g = bo->priv;
	plane_leave(g->gtt, bo->size);
	gtt_unmap(g->gtt, bo->size);
	sys_handle_close(bo->memobj);
	free(g);
}

/* What the plane can show: from the buffer's start, rows of 64 bytes' multiples. */
static int fb_create(struct drm_fb *fb)
{
	if (fb->offset || fb->pitch % 64 || fb->pitch > 32768)
		return -EINVAL;
	return 0;
}

/* ------------------------------------------------------- the display */

/* Show fb from (x, y), in the mode the pipe has. */
static void plane_show(const struct drm_fb *fb, uint32_t x, uint32_t y)
{
	const struct drm_mode_modeinfo *m = &crtc->mode;
	uint32_t ctl = fw.ctl & ~(PLANE_CTL_FORMAT_MASK | PLANE_CTL_RGBX | PLANE_CTL_TILING_MASK |
				  PLANE_CTL_ALPHA_MASK);
	wr(PLANE_CTL(panel, 1), ctl | PLANE_CTL_ENABLE | PLANE_CTL_FORMAT_8888);
	wr(PLANE_STRIDE(panel, 1), fb->pitch / 64);
	wr(PLANE_POS(panel, 1), 0);
	wr(PLANE_OFFSET(panel, 1), y << 16 | x);
	wr(PLANE_SIZE(panel, 1), (uint32_t)(m->vdisplay - 1) << 16 | (m->hdisplay - 1));
	wr(PLANE_SURF(panel, 1), ((struct gem *)fb->bo->priv)->gtt);     /* (last: it counts) */
}

/* Show the firmware's framebuffer again, as it was. */
static void plane_firmware(void)
{
	wr(PLANE_CTL(panel, 1), fw.ctl);
	wr(PLANE_STRIDE(panel, 1), fw.stride);
	wr(PLANE_POS(panel, 1), fw.pos);
	wr(PLANE_OFFSET(panel, 1), fw.offset);
	wr(PLANE_SIZE(panel, 1), fw.size);
	wr(PLANE_SURF(panel, 1), fw.surf);
}

static int set_crtc(struct drm_crtc *c, struct drm_fb *fb, uint32_t x, uint32_t y,
		    const struct drm_mode_modeinfo *mode, struct drm_connector *connector)
{
	if (!fb) {
		plane_firmware();
		return 0;
	}
	/* (Only the mode the panel is in: changing it is not done yet.) */
	const struct drm_mode_modeinfo *m = &connector->modes[0];
	if (mode->hdisplay != m->hdisplay || mode->vdisplay != m->vdisplay ||
	    mode->htotal != m->htotal || mode->vtotal != m->vtotal || mode->clock != m->clock)
		return -EINVAL;
	c->mode = *mode;                /* (libdrmsrv sets it too, after) */
	plane_show(fb, x, y);
	return 0;
}

static int page_flip(struct drm_crtc *c, struct drm_fb *fb)
{
	plane_show(fb, c->x, c->y);
	return 0;
}

/* (What is drawn is in memory at once: the buffers are write-combining.) */
static int dirty(struct drm_fb *fb, const struct drm_clip_rect *clips, unsigned n)
{
	(void)fb;
	(void)clips;
	(void)n;
	return 0;
}

/* -------------------------------------------------------- the cursor */

/*
 * Two images of 64 by 64, ARGB8888, shown in turn: one is made while
 * the other is shown.
 */
#define CURSOR_SIZE     64
#define CURSOR_BYTES    (CURSOR_SIZE * CURSOR_SIZE * 4)

static uint32_t *cursor_pixels;         /* (mapped: both images) */
static uint32_t cursor_gtt;
static unsigned cursor_next;            /* the image to make next */
static uint32_t cursor_base;            /* the one shown (0: none) */

/*
 * The cursor's part of the display's buffer, which the firmware gave
 * it none of (the plane has it all from block 0): the 8 blocks after
 * the plane's, as Linux gives a cursor on Gen 9; and its watermark for
 * level 0, a line and 7 blocks (it is fetched as soon as that is free).
 * Levels 1 and up stay off: the memory's deeper sleeps wait for it.
 * They count from CURBASE's write, as the rest.
 */
static void cursor_buffer(void)
{
	uint32_t plane_end = (rd(PLANE_BUF_CFG(panel, 1)) >> 16) & 0x3ff;
	wr(CUR_BUF_CFG(panel), (plane_end + 8) << 16 | (plane_end + 1));
	wr(CUR_WM(panel, 0), WM_ENABLE | WM_LINES(1) | WM_BLOCKS(7));
	for (int l = 1; l < 8; l++)
		wr(CUR_WM(panel, l), 0);
}

static void cursor_arm(void)
{
	wr(CURCNTR(panel), cursor_base ? CURCNTR_64_ARGB : 0);
	wr(CURBASE(panel), cursor_base ? cursor_base : cursor_gtt);     /* (last: it counts) */
}

static int cursor_set(struct drm_crtc *c, struct drm_bo *bo, uint32_t w, uint32_t h,
		      int32_t hot_x, int32_t hot_y)
{
	(void)c;
	(void)hot_x;
	(void)hot_y;
	if (!bo) {
		cursor_base = 0;
		cursor_arm();
		return 0;
	}
	uint32_t *img = cursor_pixels + cursor_next * CURSOR_SIZE * CURSOR_SIZE;
	memset(img, 0, CURSOR_BYTES);
	for (uint32_t y = 0; y < h; y++) {
		long err = sys_memobj_read(bo->memobj, (uint64_t)y * bo->pitch,
					   img + y * CURSOR_SIZE, w * 4);
		if (err < 0)
			return err;
	}
	cursor_base = cursor_gtt + cursor_next * CURSOR_BYTES;
	cursor_next ^= 1;
	cursor_arm();
	return 0;
}

/* (CURPOS has each as a sign and a magnitude.) */
static int cursor_move(struct drm_crtc *c, int32_t x, int32_t y)
{
	(void)c;
	uint32_t ypos = y < 0 ? 1u << 15 | (uint32_t)(-y & 0xfff) : (uint32_t)(y & 0xfff);
	uint32_t xpos = x < 0 ? 1u << 15 | (uint32_t)(-x & 0xfff) : (uint32_t)(x & 0xfff);
	wr(CURPOS(panel), ypos << 16 | xpos);
	cursor_arm();
	return 0;
}

/* --------------------------------------------- the vertical blanks */

static int irq_ep = -1;
static uint64_t blank_at;               /* the last one's time (sys_clock) */
static unsigned blanks;                 /* not yet told to libdrmsrv */

/*
 * The pipe's interrupt: the master switch off while its cause is
 * cleared, so that the next is a new message (MSI).
 */
static void interrupts(void *arg)
{
	(void)arg;
	for (;;) {
		struct ipc_msg m = { 0 };
		if (ipc_recv(irq_ep, &m) < 0)
			continue;
		uint64_t now = sys_clock();
		wr(MASTER_IRQ, 0);
		uint32_t iir = rd(DE_PIPE_IIR(panel));
		wr(DE_PIPE_IIR(panel), iir);
		wr(MASTER_IRQ, MASTER_IRQ_ENABLE);
		if (iir & DE_PIPE_VBLANK) {
			__atomic_store_n(&blank_at, now, __ATOMIC_RELAXED);
			__atomic_add_fetch(&blanks, 1, __ATOMIC_RELEASE);
			drm_notify();
		}
	}
}

static void notify(void)
{
	unsigned n = __atomic_exchange_n(&blanks, 0, __ATOMIC_ACQUIRE);
	uint64_t at = __atomic_load_n(&blank_at, __ATOMIC_RELAXED);
	while (n-- > 0)
		drm_vblank(crtc, at);
}

/* The pipe's vertical blanks, by MSI: true if one came within 100 ms. */
static bool blanks_on(void)
{
	if ((irq_ep = sys_endpoint_create()) < 0 || pci_enable_msi(&i915_dev, irq_ep, 1) < 0)
		return false;
	wr(MASTER_IRQ, 0);
	wr(DE_PIPE_IMR(panel), ~0u);
	wr(DE_PIPE_IER(panel), DE_PIPE_VBLANK);
	wr(DE_PIPE_IIR(panel), ~0u);
	wr(DE_PIPE_IIR(panel), ~0u);     /* (it may hold two: Intel's advice) */
	wr(DE_PIPE_IMR(panel), ~DE_PIPE_VBLANK);
	wr(MASTER_IRQ, MASTER_IRQ_ENABLE);
	struct ipc_msg m = { 0 };
	if (ipc_recv_until(irq_ep, sys_clock() + 100000000, &m) < 0)
		return false;
	/* (As the thread does for each.) */
	wr(MASTER_IRQ, 0);
	wr(DE_PIPE_IIR(panel), rd(DE_PIPE_IIR(panel)));
	wr(MASTER_IRQ, MASTER_IRQ_ENABLE);
	return true;
}

static void blanks_off(void)
{
	wr(MASTER_IRQ, 0);
	wr(DE_PIPE_IMR(panel), ~0u);
	wr(DE_PIPE_IER(panel), 0);
	wr(DE_PIPE_IIR(panel), ~0u);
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
 * has it (the clock to 10 kHz, which the link's M/N gives roughly), as
 * modes are not set yet; if it has none like it, the firmware's.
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
	(void)c;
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

/* ------------------------------------------------------------- serving */

/* Told to end: the firmware's framebuffer shown again (the console's), and out. */
static void ended(int sig)
{
	(void)sig;
	blanks_off();
	cursor_base = 0;
	cursor_arm();
	plane_firmware();
	/* (Before our memory goes with us: the firmware's surface shown.) */
	for (int i = 0; i < 100 && (rd(PLANE_SURFLIVE(panel, 1)) & ~0xfffu) != (fw.surf & ~0xfffu); i++)
		usleep(1000);
	_exit(0);
}

static struct drm_inix_pciinfo pciinfo;     /* (serve) */

static struct drm_driver driver = {
	.name = "i915", .desc = "Intel Graphics", .date = "0",
	.major = 0, .minor = 0, .patchlevel = 0,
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
	.notify = notify,
};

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

/* Serve the panel, as the firmware lit it. */
static int serve(void)
{
	openlog("i915", 0, LOG_KERN);
	if (i915_attach(false) < 0)
		return 0;               /* (nothing to drive) */
	panel = i915_edp_pipe();
	uint32_t ctl = panel >= 0 ? rd(PLANE_CTL(panel, 1)) : 0;
	if (!(ctl & PLANE_CTL_ENABLE)) {
		syslog(LOG_ERR, "card0: the firmware lit no built-in panel: other outputs are "
		       "not driven yet");
		return 1;
	}
	fw.ctl = ctl;
	fw.stride = rd(PLANE_STRIDE(panel, 1));
	fw.pos = rd(PLANE_POS(panel, 1));
	fw.size = rd(PLANE_SIZE(panel, 1));
	fw.offset = rd(PLANE_OFFSET(panel, 1));
	fw.surf = rd(PLANE_SURF(panel, 1));

	uint64_t stolen, gtt_size;
	uint32_t stolen_base;
	i915_stolen(&stolen_base, &stolen, &gtt_size);
	uint64_t space = gtt_size / 8 * 4096;   /* (what the GTT's entries reach) */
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
	dma_res = pci_dma_resource(&i915_dev);

	/* The scratch page, and the cursor's two images. */
	long s = dma_res >= 0 ? sys_memobj_create_wc(4096, dma_res) : -ENOMEM;
	if (s < 0 || sys_memobj_pages(s, 0, &scratch, 1, dma_res) != 1) {
		syslog(LOG_ERR, "card0: cannot set the device up: %s",
		       strerror(s < 0 ? (int)-s : ENOMEM));
		return 1;
	}
	gtt_init();
	long h = dma_res >= 0 ? sys_memobj_create_wc(2 * CURSOR_BYTES, dma_res) : -ENOMEM;
	long va = h >= 0 ? sys_vm_map_obj(h, 0, 2 * CURSOR_BYTES, PROT_READ | PROT_WRITE) : h;
	if (va < 0 || !(cursor_gtt = gtt_map(h, 2 * CURSOR_BYTES))) {
		syslog(LOG_ERR, "card0: cannot set the device up: %s",
		       strerror(va < 0 ? (int)-va : ENOMEM));
		return 1;
	}
	cursor_pixels = (uint32_t *)va;
	cursor_buffer();

	pciinfo = (struct drm_inix_pciinfo){
		.bus = i915_dev.bus, .dev = i915_dev.dev, .func = i915_dev.fn,
		.revision_id = pci_read8(&i915_dev, 0x08),
		.vendor_id = i915_dev.vendor, .device_id = i915_dev.device,
		.subvendor_id = pci_read16(&i915_dev, 0x2c),
		.subdevice_id = pci_read16(&i915_dev, 0x2e),
	};
	struct drm_encoder *e = (crtc = drm_add_crtc()) ?
				drm_add_encoder(DRM_MODE_ENCODER_TMDS, crtc) : NULL;
	struct drm_connector *conn = e ? drm_add_connector(DRM_MODE_CONNECTOR_eDP, e) : NULL;
	if (!conn)
		return 1;
	conn->connected = true;
	edp_mode(&conn->modes[0]);
	conn->nmodes = 1;
	panel_edid(conn, DDI_FUNC_PORT(rd(TRANS_DDI_FUNC_CTL_EDP)));

	struct sigaction sa = { .sa_handler = ended };
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	bool irq = blanks_on() && thread_create(interrupts, NULL, 16384) >= 0;
	if (!irq) {
		blanks_off();
		driver.vblank_irq = false;      /* (kept by the clock, then) */
	}
	const struct drm_mode_modeinfo *m = &conn->modes[0];
	syslog(LOG_INFO, "card0: %s, %s: eDP %ux%u at %u Hz, from pipe %c%s",
	       i915_name(i915_dev.device), i915_platform(i915_dev.device), m->hdisplay,
	       m->vdisplay, m->vrefresh, 'A' + panel, irq ? "" : " (no vertical blank interrupts)");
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
