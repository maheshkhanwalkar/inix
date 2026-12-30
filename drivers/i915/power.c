/*
 * The display's power: power well 2, the display's C states (DC5,
 * DC6), and the firmware that takes the display in and out of them
 * (the DMC), as Linux's i915 has them on Skylake and Kaby Lake.
 *
 * Power well 2 powers the pipes but A, the transcoders but eDP's, the
 * DDIs but A, and their AUX channels: what an HDMI or DisplayPort
 * display needs, not the panel.  It is held (pw2_get) while such a pipe
 * is lit, and for an AUX transfer on such a port; with none, it is off.
 *
 * In DC5 and DC6 the display's own power (power well 1, the panel's
 * pipe) is off too, its registers kept and restored by the DMC: the
 * hardware enters them only when the display does nothing (its pipes
 * off, or the panel refreshing itself), so they may be allowed while
 * anything shown is in power well 1.  They are not while power well 2
 * is on, nor for what the DMC does not keep (as Linux's "DC off" well
 * has it): AUX A's transfers, a mode set, and the GT awake (its
 * interrupts).  Each of those holds them off (dc_off_get); they are
 * allowed again 100 ms after the last lets go, as Linux puts the GT's
 * hold (as it parks, each frame a client draws) off.
 */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <inix/sys.h>
#include "i915.h"
#include "i915reg.h"

#define DMC_FILE        "/local/lib/firmware/i915/kbl_dmc_ver1_04.bin"
#define DMC_MAX         0x3000                  /* (Linux's, for Kaby Lake's) */
#define DC_DELAY_NS     100000000ull            /* (Linux's intel_display_power_put_async) */

static unsigned pw2_refs, dc_refs;
static bool pw2_on;
static bool dmc;                                /* the DMC runs: DC states may be allowed */
static bool dc_on;                              /* they are */
static uint64_t dc_at;                          /* when they may be (0: not yet) */
static unsigned dmc_tries;                      /* (its file looked for again, each second) */
static uint64_t dmc_at;

static bool dmc_load(void);

/* Wait (at most us) until reg's bits are as want: false if not. */
static bool wait_us(uint32_t reg, uint32_t bits, uint32_t want, unsigned us)
{
	uint64_t deadline = sys_clock() + (uint64_t)us * 1000;
	while ((rd(reg) & bits) != want)
		if (sys_clock() > deadline)
			return false;
	return true;
}

/* ---------------------------------------------------------- DC states */

/*
 * DC_STATE_EN as asked: a write may not hold (the DMC writing its
 * own), so it is written until it reads back so a few times over, as
 * Linux's gen9_write_dc_state does.
 */
static void dc_state(uint32_t state)
{
	uint32_t v = (rd(DC_STATE_EN) & ~DC_STATE_UPTO_MASK) | state;
	int rewrites = 0, rereads = 0;
	wr(DC_STATE_EN, v);
	while (rewrites < 100) {
		if (rd(DC_STATE_EN) != v) {
			wr(DC_STATE_EN, v);
			rewrites++;
			rereads = 0;
		} else if (rereads++ > 5) {
			return;
		}
	}
	syslog(LOG_ERR, "card0: DC states: 0x%x does not hold (0x%x)", v, rd(DC_STATE_EN));
}

void dc_off_get(void)
{
	dc_refs++;
	dc_at = 0;
	if (dc_on) {
		dc_state(0);            /* (done when the write is: the display is back) */
		dc_on = false;
	}
}

void dc_off_put(void)
{
	if (--dc_refs > 0 || !dmc)
		return;
	dc_at = sys_clock() + DC_DELAY_NS;
	engine_timer(dc_at);
}

/* From notify: the DMC's file looked for again, DC states allowed, if the time has come. */
void power_tick(void)
{
	if (dmc_at && sys_clock() >= dmc_at) {
		dmc_at = 0;
		if (dmc_load()) {
			if (!dc_refs)
				dc_at = sys_clock() + DC_DELAY_NS;
		} else if (++dmc_tries < 60) {
			dmc_at = sys_clock() + 1000000000ull;
		} else {
			syslog(LOG_NOTICE, "card0: no DMC firmware (%s): no DC states", DMC_FILE);
		}
	}
	if (dmc_at)
		engine_timer(dmc_at);
	if (!dc_at)
		return;
	if (sys_clock() < dc_at) {
		engine_timer(dc_at);    /* (the engine's timer may have been sooner) */
		return;
	}
	dc_at = 0;
	/* Wa Display #1183 (Skylake, Kaby Lake): the other way out of them. */
	wr(CHICKEN_DCPR_1, rd(CHICKEN_DCPR_1) | DCPR_ALT_DC_EXIT);
	dc_state(DC_STATE_UPTO_DC6);
	dc_on = true;
}

/* -------------------------------------------------------- power well 2 */

static void pw2_power(bool on)
{
	if (on) {
		wr(PWR_WELL_CTL2, rd(PWR_WELL_CTL2) | PWR_WELL_REQ(PWR_WELL_2));
		if (!wait_us(PWR_WELL_CTL2, PWR_WELL_STATE(PWR_WELL_2), PWR_WELL_STATE(PWR_WELL_2), 1000) ||
		    !wait_us(FUSE_STATUS, FUSE_PG_DIST(2), FUSE_PG_DIST(2), 1000))
			syslog(LOG_ERR, "card0: power well 2 does not come on");
		/* (Its VGA plane is on again as it powers on: off, Linux's i915 says.) */
		wr(VGACNTRL, VGA_DISP_DISABLE);
	} else {
		wr(PWR_WELL_CTL2, rd(PWR_WELL_CTL2) & ~PWR_WELL_REQ(PWR_WELL_2));
		if (!wait_us(PWR_WELL_CTL2, PWR_WELL_STATE(PWR_WELL_2), 0, 1000))
			syslog(LOG_WARNING, "card0: power well 2 stays on (asked for: 0x%08x)",
			       rd(PWR_WELL_CTL1) | rd(PWR_WELL_CTL2) | rd(PWR_WELL_CTL4));
	}
	pw2_on = on;
}

void pw2_get(void)
{
	if (pw2_refs++ > 0)
		return;
	dc_off_get();
	if (!pw2_on)
		pw2_power(true);
}

void pw2_put(void)
{
	if (--pw2_refs > 0)
		return;
	pw2_power(false);
	dc_off_put();
}

/* ------------------------------------------------------------ the DMC */

/* The file's headers, as Linux's intel_dmc.c has them (version 1 of each: Kaby Lake's). */
struct css_header {
	uint32_t module_type, header_len, header_ver, module_id, module_vendor, date, size;
	uint32_t key_size, modulus_size, exponent_size, reserved1[12], version, reserved2[8];
	uint32_t kernel_header_info;
};

struct package_header {
	uint8_t header_len, header_ver, reserved[10];
	uint32_t num_entries;
};

struct fw_info {
	uint8_t reserved1, dmc_id;
	char stepping, substepping;
	uint32_t offset, reserved2;
};

struct dmc_header {
	uint32_t signature;
	uint8_t header_len, header_ver;
	uint16_t dmcc_ver;
	uint32_t project, fw_size, fw_version, mmio_count;
	uint32_t mmioaddr[8], mmiodata[8];
	char dfile[32];
	uint32_t reserved1[2];
};

_Static_assert(sizeof(struct css_header) == 128, "CSS header");
_Static_assert(sizeof(struct package_header) == 16, "package header");
_Static_assert(sizeof(struct fw_info) == 12, "firmware entry");
_Static_assert(sizeof(struct dmc_header) == 128, "DMC header");

/*
 * The DMC's program and its registers' values, from the file: its
 * first entry that suits any stepping (Kaby Lake's file has only one).
 * 0, or -errno having said why.
 */
static int dmc_parse(const uint8_t *f, size_t n, const uint32_t **prog, uint32_t *words,
		     const struct dmc_header **h, uint32_t *version)
{
	const struct css_header *css = (const void *)f;
	if (n < sizeof(*css) || css->header_len * 4 != sizeof(*css))
		return -EINVAL;
	*version = css->version;
	size_t at = sizeof(*css);
	const struct package_header *pkg = (const void *)(f + at);
	if (n < at + sizeof(*pkg) || pkg->header_ver != 1 || pkg->num_entries > 20 ||
	    n < at + pkg->header_len * 4u || pkg->header_len * 4u < sizeof(*pkg) + 20 * 12)
		return -EINVAL;
	const struct fw_info *info = (const void *)(f + at + sizeof(*pkg));
	size_t body = at + pkg->header_len * 4u;
	for (uint32_t i = 0; i < pkg->num_entries; i++) {
		if (info[i].stepping != '*' || info[i].substepping != '*')
			continue;
		size_t d = body + info[i].offset * 4u;
		if (d + sizeof(**h) > n)
			return -EINVAL;
		*h = (const void *)(f + d);
		if ((*h)->signature != 0x40403e3e || (*h)->header_ver != 1 ||
		    (*h)->header_len != sizeof(**h) || (*h)->mmio_count > 8 ||
		    (*h)->fw_size * 4u > DMC_MAX || d + sizeof(**h) + (*h)->fw_size * 4u > n)
			return -EINVAL;
		for (uint32_t j = 0; j < (*h)->mmio_count; j++)
			if ((*h)->mmioaddr[j] < DMC_MMIO_FIRST || (*h)->mmioaddr[j] > DMC_MMIO_LAST)
				return -EINVAL;
		*prog = (const uint32_t *)(f + d + sizeof(**h));
		*words = (*h)->fw_size;
		return 0;
	}
	return -ENOENT;
}

/*
 * Load the DMC (Linux's intel_dmc_load_program): its program, then its
 * registers; then DC states may be allowed.  Its file is a port's, in
 * /local, which may be mounted after the driver starts (power_tick
 * looks again for a minute); without it the display keeps its power,
 * as without Linux's DMC.  false if the file is not there.
 */
static bool dmc_load(void)
{
	FILE *fp = fopen(DMC_FILE, "r");
	if (!fp)
		return false;
	static uint8_t f[DMC_MAX + 1024];
	size_t n = fread(f, 1, sizeof(f), fp);
	fclose(fp);
	const uint32_t *prog;
	const struct dmc_header *h;
	uint32_t words, version;
	int err = dmc_parse(f, n, &prog, &words, &h, &version);
	if (err) {
		syslog(LOG_ERR, "card0: %s: not DMC firmware for Kaby Lake", DMC_FILE);
		return true;
	}
	for (uint32_t i = 0; i < words; i++)
		wr(DMC_PROGRAM(i), prog[i]);
	for (uint32_t i = 0; i < h->mmio_count; i++)
		wr(h->mmioaddr[i], h->mmiodata[i]);
	wr(DC_STATE_DEBUG, rd(DC_STATE_DEBUG) | DC_DEBUG_MASK_CORES | DC_DEBUG_MASK_MEMORY_UP);
	dmc = true;
	syslog(LOG_INFO, "card0: DMC firmware %u.%u", version >> 16, version & 0xffff);
	return true;
}

/* ------------------------------------------------------------- setup */

/*
 * The wells as the firmware left them become the driver's (Linux's
 * hsw_power_well_sync_hw): its requests (the BIOS's) moved to ours.
 * No DC state until the DMC is loaded, and none while we set up.
 */
void power_init(void)
{
	uint32_t bios = rd(PWR_WELL_CTL1) & PWR_WELL_REQ_ALL;
	wr(PWR_WELL_CTL2, rd(PWR_WELL_CTL2) | bios);
	wr(PWR_WELL_CTL1, rd(PWR_WELL_CTL1) & ~bios);
	pw2_on = rd(PWR_WELL_CTL2) & PWR_WELL_REQ(PWR_WELL_2);
	dc_state(0);
	dc_refs = 1;
	/* (Kaby Lake's file is Coffee and Comet Lake's too, as Linux has it; Skylake's is not ours.) */
	if ((i915_dev.device >> 8) == 0x19)
		return;
	if (!dmc_load())
		dmc_at = sys_clock() + 1000000000ull;   /* (power_tick: again, once we serve) */
}

/* Set up: power well 2 off if nothing has it, and DC states allowed. */
void power_ready(void)
{
	if (!pw2_refs && pw2_on)
		pw2_power(false);
	dc_off_put();
	if (dmc_at)
		engine_timer(dmc_at);
}

/* The driver ends: the display's power as the firmware may want it (DC states off, power well 2 on). */
void power_stop(void)
{
	dc_off_get();
	if (!pw2_on)
		pw2_power(true);
}

/* For i915 -i: what the DMC did. */
void power_info(void)
{
	printf("DMC: %s; DC states: 0x%x; DC5 entered %u times, DC6 %u\n",
	       rd(DMC_PROGRAM(0)) ? "loaded" : "not loaded", rd(DC_STATE_EN),
	       rd(DMC_DC3_DC5_COUNT), rd(DMC_DC5_DC6_COUNT));
}
