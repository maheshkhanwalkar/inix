/*
 * i915: Intel's integrated graphics, Gen 9 and 9.5 (Skylake to Comet
 * Lake: HD and UHD Graphics 5xx and 6xx).  So far it only looks: root
 * runs it by hand, and it takes the GPU (through /srv/pci: only with
 * its DMA confined by the IOMMU), says what it is and what the firmware
 * left on the display, and gives it back.  Nothing is written to the
 * device.
 *
 * What it reads is what the driver will start from: the firmware
 * (UEFI's GOP) lit the built-in panel, through a pipe, the eDP
 * transcoder and DDI A, showing a framebuffer in stolen memory through
 * the pipe's primary plane; the plane's surface is an address in the
 * global GTT, whose entry is the page's physical address.  Keeping that
 * mode and flipping the plane to buffers of ours is the next step.
 *
 * Registers: i915reg.h, from Intel's public manuals.
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inix/pci.h>
#include <inix/sys.h>
#include "i915reg.h"

static volatile uint8_t *regs;          /* BAR 0: the registers, then the GTT */
static uint64_t regs_size;

static uint32_t rd(uint32_t reg)
{
	return *(volatile uint32_t *)(regs + reg);
}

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

static const char *name(uint16_t id)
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
	uint64_t gtt = regs_size / 2, at = gtt + (uint64_t)(surf >> 12) * 8;
	if (at + 8 <= regs_size) {
		uint64_t pte = *(volatile uint64_t *)(regs + at);
		if (pte & GTT_PRESENT)
			printf("  its first page: physical 0x%llx\n",
			       (unsigned long long)GTT_ADDR(pte));
		else
			printf("  its first page: not in the GTT\n");
	}
	printf("  cursor: %s\n", rd(CURCNTR(pipe)) & 0x3f ? "on" : "off");     /* (its mode) */
}

static void timings(const char *what, uint32_t h, uint32_t v)
{
	printf("  %s: %ux%u, %ux%u in all\n", what, (h & 0x1fff) + 1, (v & 0x1fff) + 1,
	       ((h >> 16) & 0x1fff) + 1, ((v >> 16) & 0x1fff) + 1);
}

static void display(void)
{
	/* The built-in panel: the eDP transcoder, and the pipe feeding it. */
	uint32_t edp = rd(TRANS_DDI_FUNC_CTL_EDP);
	int edp_pipe = -1;
	if (edp & DDI_FUNC_ENABLE) {
		unsigned in = DDI_FUNC_EDP_INPUT(edp);
		edp_pipe = in == 5 ? 1 : in == 6 ? 2 : 0;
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
	printf("power wells: 0x%08x\n", rd(PWR_WELL_CTL2));
}

int main(void)
{
	struct pci_dev d = { 0 };
	bool found = false;

	/* The display controller of Intel's (the first, as there is only one). */
	while (!found && pci_find_class(0x03, -1, -1, &d)) {
		if (d.vendor == 0x8086 && platform(d.device))
			found = true;
		else
			pci_release(&d);
	}
	if (!found) {
		printf("i915: no Intel graphics of Gen 9 to drive (or none we may: root, an IOMMU)\n");
		return 1;
	}
	printf("i915: pci0:%u:%u:%u: %04x:%04x rev %02x: %s, %s\n", d.bus, d.dev, d.fn,
	       d.vendor, d.device, pci_read8(&d, 0x08), name(d.device), platform(d.device)->name);

	uint64_t aperture = 0;
	regs = pci_map_bar(&d, 0, MAP_UNCACHED, &regs_size);
	volatile void *ap = pci_map_bar(&d, 2, MAP_UNCACHED, &aperture);
	uint16_t ggc = pci_read16(&d, GGC);
	uint32_t bdsm = pci_read32(&d, BDSM) & 0xfff00000u, gms = GGC_GMS(ggc);
	uint64_t stolen = gms < 0xf0 ? (uint64_t)gms << 25 : (uint64_t)(gms - 0xf0 + 1) << 22;
	printf("registers and GTT: %llu MiB; aperture: %llu MiB%s\n",
	       (unsigned long long)regs_size >> 20, (unsigned long long)aperture >> 20,
	       ap ? "" : " (not mapped)");
	printf("stolen memory: %llu MiB at 0x%x; GTT: %u MiB of entries\n",
	       (unsigned long long)stolen >> 20, bdsm,
	       GGC_GGMS(ggc) ? 1u << GGC_GGMS(ggc) : 0);
	if (!regs) {
		printf("i915: cannot map the registers\n");
		pci_release(&d);
		return 1;
	}
	display();
	pci_release(&d);
	return 0;
}
