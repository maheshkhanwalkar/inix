/*
 * i915 -i: what the GPU is, and what the firmware (or the driver) left
 * on the display, read and said; nothing is written to the device.
 *
 * The firmware (UEFI's GOP) lit the built-in panel, through a pipe, the
 * eDP transcoder and DDI A, showing a framebuffer in stolen memory
 * through the pipe's primary plane; the plane's surface is an address
 * in the global GTT, whose entry is the page's physical address.
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <inix/drmsrv.h>
#include <inix/pci.h>
#include <inix/sys.h>
#include "i915.h"
#include "i915reg.h"

/* What the GPU is, by its device ID: the IDs of a few, the platform of the rest. */
static const struct {
	uint16_t id;
	const char *name;
} known[] = {
	{ 0x1912, "HD Graphics 530" }, { 0x1916, "HD Graphics 520" },
	{ 0x191b, "HD Graphics 530" }, { 0x191e, "HD Graphics 515" },
	{ 0x1926, "Iris Graphics 540" }, { 0x1927, "Iris Graphics 550" },
	{ 0x5906, "HD Graphics 610" }, { 0x5912, "HD Graphics 630" },
	{ 0x5916, "HD Graphics 620" }, { 0x5917, "UHD Graphics 620" },
	{ 0x591b, "HD Graphics 630" }, { 0x591e, "HD Graphics 615" },
	{ 0x5926, "Iris Plus Graphics 640" }, { 0x5927, "Iris Plus Graphics 650" },
	{ 0x3e91, "UHD Graphics 630" }, { 0x3e92, "UHD Graphics 630" },
	{ 0x3e9b, "UHD Graphics 630" }, { 0x3ea0, "UHD Graphics 620" },
	{ 0x9b41, "UHD Graphics" }, { 0x9bc4, "UHD Graphics" },
};

/*
 * The platforms, by their device IDs' high byte.  What differs between
 * generations is to be here (registers, the GTT's entries, how planes
 * are programmed), so that another is a row more; Gen 9's are all one.
 */
static const struct platform {
	uint8_t id_high;
	const char *name;
	int gen;                        /* the GPU's, 9 for 9.5 too (its display is the same) */
} platforms[] = {
	{ 0x19, "Skylake (Gen 9)", 9 },
	{ 0x59, "Kaby Lake (Gen 9.5)", 9 },
	{ 0x87, "Kaby Lake (Gen 9.5)", 9 },     /* (Amber Lake) */
	{ 0x3e, "Coffee Lake (Gen 9.5)", 9 },
	{ 0x9b, "Comet Lake (Gen 9.5)", 9 },
};

static const struct platform *platform(uint16_t id)
{
	for (size_t i = 0; i < sizeof(platforms) / sizeof(platforms[0]); i++)
		if (platforms[i].id_high == id >> 8)
			return &platforms[i];
	return NULL;
}

const char *i915_platform(uint16_t id)
{
	const struct platform *p = platform(id);
	return p ? p->name : NULL;
}

const char *i915_name(uint16_t id)
{
	for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++)
		if (known[i].id == id)
			return known[i].name;
	return "Intel graphics";
}

/* The pipe a plane's surface is on, and where its pages are. */
static void plane(int pipe)
{
	uint32_t ctl = rd(PLANE_CTL(pipe, 1));
	if (!(ctl & PLANE_CTL_ENABLE)) {
		printf("  plane 1: off\n");
		return;
	}
	uint32_t size = rd(PLANE_SIZE(pipe, 1)), surf = rd(PLANE_SURF(pipe, 1)) & ~0xfffu;
	unsigned tiling = PLANE_CTL_TILING(ctl), format = PLANE_CTL_FORMAT(ctl);
	unsigned stride = (rd(PLANE_STRIDE(pipe, 1)) & 0x3ff) * (tiling == 1 ? 512 : 64);
	printf("  plane 1: %ux%u, format %u%s (%s), %s, stride %u bytes, at GTT 0x%x\n",
	       (size & 0xfff) + 1, ((size >> 16) & 0xfff) + 1, format,
	       format == 4 ? (ctl & PLANE_CTL_RGBX ? " XBGR8888" : " XRGB8888") : "",
	       format == 4 ? "8:8:8:8" : "other", tiling == 0 ? "linear" :
	       tiling == 1 ? "X-tiled" : tiling == 4 ? "Y-tiled" : "Yf-tiled", stride, surf);
	/* Its page in the GTT (the BAR's second half): there, the physical address. */
	if ((uint64_t)(surf >> 12) * 8 < i915_regs_size / 2) {
		uint64_t pte = i915_gtt()[surf >> 12];
		if (pte & GTT_PRESENT)
			printf("  its first page: physical 0x%llx\n",
			       (unsigned long long)GTT_ADDR(pte));
		else
			printf("  its first page: not in the GTT\n");
	}
	printf("  cursor: %s\n", rd(CURCNTR(pipe)) & CURCNTR_MODE ? "on" : "off");
	/* The display's buffer (its blocks: end <<16 | start), and the levels' watermarks. */
	printf("  buffer: plane 1 0x%08x, cursor 0x%08x; level 0 watermarks: plane 1 0x%08x, "
	       "cursor 0x%08x\n", rd(PLANE_BUF_CFG(pipe, 1)), rd(CUR_BUF_CFG(pipe)),
	       rd(PLANE_WM(pipe, 1, 0)), rd(CUR_WM(pipe, 0)));
}

static void timings(const char *what, uint32_t h, uint32_t v)
{
	printf("  %s: %ux%u, %ux%u in all\n", what, (h & 0x1fff) + 1, (v & 0x1fff) + 1,
	       ((h >> 16) & 0x1fff) + 1, ((v >> 16) & 0x1fff) + 1);
}

/* The panel: what its DPCD says it can do, and its EDID (over AUX: reads only). */
/* An EDID read (n: its length, or -errno): who made the display, its size and modes. */
static void report_edid(const char *what, int n, const uint8_t *edid)
{
	static struct drm_edid e;
	if (n < 0 || drm_edid_parse(edid, n, &e) < 0) {
		printf("%s: %s\n", what, n < 0 ? strerror(-n) : "not one");
		return;
	}
	printf("%s: %s %04x%s%s, %ux%u mm, %u modes:", what, e.maker, e.product,
	       e.name[0] ? " " : "", e.name, e.mm_width, e.mm_height, e.nmodes);
	for (unsigned i = 0; i < e.nmodes; i++)
		printf(" %ux%u@%u (%u kHz)%s", e.modes[i].hdisplay, e.modes[i].vdisplay,
		       e.modes[i].vrefresh, e.modes[i].clock,
		       e.modes[i].type & DRM_MODE_TYPE_PREFERRED ? "*" : "");
	printf("\n");
}

/* A DisplayPort display's DPCD (what it can do) and EDID, over port's AUX channel. */
static void dp_report(const char *what, int port)
{
	static const char *const rates[] = { [0x06] = "1.62", [0x0a] = "2.7", [0x14] = "5.4",
					     [0x1e] = "8.1" };
	uint8_t dpcd[16], edid[256];
	int n = dp_dpcd_read(port, 0, dpcd, sizeof(dpcd));
	if (n < 0) {
		printf("%s AUX: %s\n", what, strerror(-n));
		return;
	}
	printf("%s DPCD: %u.%u, %u lanes at %s Gb/s at most%s\n", what, dpcd[0] >> 4, dpcd[0] & 0xf,
	       dpcd[2] & 0x1f, dpcd[1] < sizeof(rates) / sizeof(rates[0]) && rates[dpcd[1]] ?
	       rates[dpcd[1]] : "?", dpcd[0x0d] & 0x08 ? ", its own display controls (AUX)" : "");
	report_edid(port ? "  DP EDID" : "EDID", dp_edid(port, edid, sizeof(edid)), edid);
}

static void display(void)
{
	/* The built-in panel: the eDP transcoder, and the pipe feeding it. */
	uint32_t edp = rd(TRANS_DDI_FUNC_CTL_EDP);
	int edp_pipe = i915_edp_pipe();
	if (edp_pipe >= 0) {
		printf("eDP transcoder: on, DDI %c, from pipe %c, %s\n", 'A' + DDI_FUNC_PORT(edp),
		       'A' + edp_pipe, rd(PIPECONF_EDP) & PIPECONF_STATE ? "running" : "stopped");
		timings("mode", rd(HTOTAL_EDP), rd(VTOTAL_EDP));
	} else {
		printf("eDP transcoder: off\n");
	}
	/*
	 * Each pipe feeds the eDP transcoder or its own (A, B, C: the other
	 * ports'), whose PIPECONF and timings are the transcoder's.
	 */
	static const char *const modes[8] = { "HDMI", "DVI", "DP", "DP MST", "?", "?", "?", "?" };
	for (int p = 0; p < 3; p++) {
		uint32_t src = rd(PIPESRC(p)), ddi = rd(TRANS_DDI_FUNC_CTL(p));
		bool own = ddi & DDI_FUNC_ENABLE;
		if (!own && p != edp_pipe) {
			printf("pipe %c: not in use\n", 'A' + p);
			continue;
		}
		printf("pipe %c: %ux%u, to ", 'A' + p, ((src >> 16) & 0x1fff) + 1, (src & 0x1fff) + 1);
		if (own)
			printf("transcoder %c, %s, DDI %c (%s)\n", 'A' + p,
			       rd(PIPECONF(p)) & PIPECONF_STATE ? "running" : "stopped",
			       'A' + DDI_FUNC_PORT(ddi), modes[DDI_FUNC_MODE(ddi)]);
		else
			printf("the eDP transcoder\n");
		if (own)
			timings("mode", rd(HTOTAL(p)), rd(VTOTAL(p)));
		plane(p);
	}
	printf("DDI A buffer: %s; panel power: %s; backlight: duty %u of %u\n",
	       rd(DDI_BUF_CTL(0)) & DDI_BUF_ENABLE ? "on" : "off",
	       rd(PP_STATUS) & PP_ON ? "on" : "off", rd(BLC_PWM_PCH_CTL2) & 0xffff,
	       rd(BLC_PWM_PCH_CTL2) >> 16);
	printf("power wells: 0x%08x (asked for by the firmware: 0x%08x)\n", rd(PWR_WELL_CTL2),
	       rd(PWR_WELL_CTL1));
	power_info();
	printf("GT: RC6 control 0x%08x, asleep (RC6) %llu ms in all\n", rd(RC_CONTROL),
	       (unsigned long long)rd(GT_GFX_RC6) * 128 / 100000);
	if (edp_pipe >= 0)
		dp_report("eDP", DDI_FUNC_PORT(edp));
}

/* The board's wiring, as the VBT says. */
static void board(void)
{
	static uint8_t buf[60 * 1024];
	struct vbt v;
	long n = pci_vbt(&i915_dev, buf, sizeof(buf));
	if (n < 0 || vbt_parse(buf, n, &v) < 0) {
		printf("VBT: %s\n", n < 0 ? strerror(-n) : "not one");
		return;
	}
	printf("VBT: version %d, %ld bytes, panel type %d\n", v.version, n, v.panel_type);
	for (unsigned i = 0; i < v.nports; i++) {
		char s[96];
		vbt_port_string(&v.ports[i], s, sizeof(s));
		printf("  %s\n", s);
	}
	if (v.have_edp_power)
		printf("  panel power: T1+T3 %u us, T8 %u, T9 %u, T10 %u, T11+T12 %u\n",
		       v.edp_power.t1_t3 * 100, v.edp_power.t8 * 100, v.edp_power.t9 * 100,
		       v.edp_power.t10 * 100, v.edp_power.t11_t12 * 100);
	if (v.pwm_hz)
		printf("  backlight: PWM at %u Hz%s, at least %u of 255\n", v.pwm_hz,
		       v.pwm_active_low ? ", active low" : "", v.min_brightness);
	uint32_t isr = rd(SDEISR);
	printf("hotplug: SDEISR 0x%08x, detection 0x%08x; GMBUS2 0x%08x\n", isr,
	       rd(PCH_PORT_HOTPLUG), rd(GMBUS2));
	for (unsigned i = 0; i < v.nports; i++) {
		const struct vbt_port *p = &v.ports[i];
		if (p->edp)
			continue;
		uint32_t buf_ctl = rd(DDI_BUF_CTL(p->ddi));
		printf("DDI %c: buffer %s, live %s\n", 'A' + p->ddi,
		       buf_ctl & DDI_BUF_ENABLE ? "on" : "off",
		       p->ddi && (isr & SDE_PORT_HOTPLUG(p->ddi)) ? "yes" : "no");
		/* (DDC only if no AUX: see hdmi_detect.) */
		bool live = p->ddi && (isr & SDE_PORT_HOTPLUG(p->ddi));
		if (p->dp && p->aux)
			dp_report("  DP", p->ddi);
		else if (p->hdmi && p->ddc_pin && live)
			report_edid("  HDMI EDID", hdmi_edid(p->ddc_pin, buf, 256), buf);
	}
}

int i915_edp_pipe(void)
{
	uint32_t edp = rd(TRANS_DDI_FUNC_CTL_EDP);
	if (!(edp & DDI_FUNC_ENABLE))
		return -1;
	unsigned in = DDI_FUNC_EDP_INPUT(edp);
	return in == 5 ? 1 : in == 6 ? 2 : 0;
}

void i915_stolen(uint32_t *base, uint64_t *size, uint64_t *gtt_size)
{
	uint16_t ggc = pci_read16(&i915_dev, GGC);
	unsigned gms = GGC_GMS(ggc);
	*base = pci_read32(&i915_dev, BDSM) & 0xfff00000u;
	*size = gms < 0xf0 ? (uint64_t)gms << 25 : (uint64_t)(gms - 0xf0 + 1) << 22;
	*gtt_size = GGC_GGMS(ggc) ? (1ull << GGC_GGMS(ggc)) << 20 : 0;
}

int i915_info(void)
{
	struct pci_dev *d = &i915_dev;
	printf("i915: pci0:%u:%u:%u: %04x:%04x rev %02x: %s, %s\n", d->bus, d->dev, d->fn,
	       d->vendor, d->device, pci_read8(d, 0x08), i915_name(d->device),
	       i915_platform(d->device));
	uint64_t aperture = 0, stolen, gtt;
	uint32_t base;
	volatile void *ap = pci_map_bar(d, 2, MAP_UNCACHED, &aperture);
	i915_stolen(&base, &stolen, &gtt);
	printf("registers and GTT: %llu MiB; aperture: %llu MiB%s\n",
	       (unsigned long long)i915_regs_size >> 20, (unsigned long long)aperture >> 20,
	       ap ? "" : " (not mapped)");
	printf("stolen memory: %llu MiB at 0x%x; GTT: %llu MiB of entries\n",
	       (unsigned long long)stolen >> 20, base, (unsigned long long)gtt >> 20);
	display();
	board();
	return 0;
}
