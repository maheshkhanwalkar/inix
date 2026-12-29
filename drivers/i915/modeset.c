/*
 * Lighting an output the firmware did not: its port's power, a DPLL for
 * its clock, the port's DDI and its signal's levels, a transcoder with
 * the mode's timings and the pipe feeding it, in the order Intel's
 * manuals ("Sequences for HDMI and DVI") and Linux's i915 (MIT) have
 * them; and back off, in the reverse.  The planes are i915.c's.
 *
 * HDMI is sent as DVI (TRANS_DDI_FUNC_CTL's mode): the same signal,
 * without HDMI's info frames, so a display takes it as RGB of the full
 * range, as a computer's; audio would need HDMI's.  Modes of up to
 * 300 MHz: HDMI 1.4's (more needs scrambling, which this port lacks).
 *
 * DisplayPort (SST, one stream) is a link of 1, 2 or 4 lanes at a
 * fixed rate, which is trained (the display tells the levels it wants
 * over the AUX channel), then carries the pixels in packets, the
 * transcoder's M/N saying how many to how many of the link's symbols.
 * A USB-C port's DisplayPort is so too: the laptop's own controller
 * switches the port to it (DisplayPort's "alternate mode"), and turns
 * the plug's way up for us.
 */
#include <errno.h>
#include <syslog.h>
#include <unistd.h>
#include <inix/drmsrv.h>
#include <inix/sys.h>
#include "i915.h"
#include "i915reg.h"

/* Wait (at most ms) until reg's bits are as want: false if not. */
static bool wait_for(uint32_t reg, uint32_t bits, uint32_t want, unsigned ms)
{
	uint64_t deadline = sys_clock() + (uint64_t)ms * 1000000;
	while ((rd(reg) & bits) != want)
		if (sys_clock() > deadline)
			return false;
	return true;
}

/*
 * The power the port needs: power well 2 (the pipes but A, and the
 * DDIs but A) and the DDI's IO.  The driver's requests, kept while it
 * runs (the firmware's are its own).
 */
static int ddi_power(int ddi)
{
	uint32_t want = PWR_WELL_REQ(PWR_WELL_2) | PWR_WELL_REQ(PWR_WELL_DDI(ddi));
	wr(PWR_WELL_CTL2, rd(PWR_WELL_CTL2) | want);
	uint32_t state = PWR_WELL_STATE(PWR_WELL_2) | PWR_WELL_STATE(PWR_WELL_DDI(ddi));
	return wait_for(PWR_WELL_CTL2, state, state, 20) ? 0 : -ETIMEDOUT;
}

/*
 * A DPLL's dividers for HDMI's clock (the "WRPLL" sum, as Linux's
 * skl_ddi_calculate_wrpll): the DCO, at 8.4, 9 or 9.6 GHz, at most 1%
 * above or 6% below, is the AFE's clock (five times the pixels') times a
 * divider p, which is p0 * p1 * p2; it is set as a multiple of the 24
 * MHz reference, with 15 bits of fraction.
 */
struct wrpll {
	uint32_t cfgcr1, cfgcr2;
};

static void wrpll_multipliers(unsigned p, unsigned *p0, unsigned *p1, unsigned *p2)
{
	*p0 = *p1 = *p2 = 1;
	if (p % 2 == 0) {
		unsigned half = p / 2;
		if (half == 1 || half == 2 || half == 3 || half == 5)
			*p0 = 2, *p1 = 1, *p2 = half;
		else if (half % 2 == 0)
			*p0 = 2, *p1 = half / 2, *p2 = 2;
		else if (half % 3 == 0)
			*p0 = 3, *p1 = half / 3, *p2 = 2;
		else if (half % 7 == 0)
			*p0 = 7, *p1 = half / 7, *p2 = 2;
	} else if (p == 3 || p == 9) {
		*p0 = 3, *p1 = 1, *p2 = p / 3;
	} else if (p == 5 || p == 7) {
		*p0 = p, *p1 = 1, *p2 = 1;
	} else if (p == 15) {
		*p0 = 3, *p1 = 1, *p2 = 5;
	} else if (p == 21) {
		*p0 = 7, *p1 = 1, *p2 = 3;
	} else if (p == 35) {
		*p0 = 7, *p1 = 1, *p2 = 5;
	}
}

static int wrpll(uint32_t khz, struct wrpll *w)
{
	static const uint64_t central[3] = { 8400000000ull, 9000000000ull, 9600000000ull };
	static const uint8_t even[] = { 4, 6, 8, 10, 12, 14, 16, 18, 20, 24, 28, 30, 32, 36, 40,
					42, 44, 48, 52, 54, 56, 60, 64, 66, 68, 70, 72, 76, 78,
					80, 84, 88, 90, 92, 96, 98 };
	static const uint8_t odd[] = { 3, 5, 7, 9, 15, 21, 35 };
	static const struct { const uint8_t *p; size_t n; } lists[2] = {
		{ even, sizeof(even) }, { odd, sizeof(odd) },
	};
	uint64_t afe = (uint64_t)khz * 1000 * 5, best_dev = UINT64_MAX, best_central = 0;
	unsigned best_p = 0;
	for (int l = 0; l < 2 && !best_p; l++) {         /* (an even divider if any will do) */
		for (int c = 0; c < 3 && best_dev; c++) {
			for (size_t i = 0; i < lists[l].n && best_dev; i++) {
				uint64_t dco = lists[l].p[i] * afe;
				uint64_t diff = dco > central[c] ? dco - central[c] : central[c] - dco;
				uint64_t dev = 10000 * diff / central[c];
				if (dev < (dco >= central[c] ? 100u : 600u) && dev < best_dev) {
					best_dev = dev;
					best_central = central[c];
					best_p = lists[l].p[i];
				}
			}
		}
	}
	if (!best_p)
		return -EINVAL;
	unsigned p0, p1, p2;
	wrpll_multipliers(best_p, &p0, &p1, &p2);
	uint64_t dco = (uint64_t)p0 * p1 * p2 * afe;
	uint32_t integer = dco / 24000000;
	uint32_t fraction = (dco / 24 - (uint64_t)integer * 1000000) * 0x8000 / 1000000;
	uint32_t cf = best_central == 9600000000ull ? 0 : best_central == 9000000000ull ? 1 : 3;
	uint32_t pdiv = p0 == 1 ? 0 : p0 == 2 ? 1 : p0 == 3 ? 2 : 4;
	uint32_t kdiv = p2 == 5 ? 0 : p2 == 2 ? 1 : p2 == 3 ? 2 : 3;
	w->cfgcr1 = DPLL_CFGCR1_FREQ_ENABLE | fraction << 9 | integer;
	w->cfgcr2 = p1 << 8 | (p1 != 1) << 7 | kdiv << 5 | pdiv << 2 | cf;
	return 0;
}

/* DPLL pll (1 to 3) running at khz for HDMI, and given to DDI ddi. */
static int pll_on(int pll, int ddi, uint32_t khz)
{
	struct wrpll w;
	if (wrpll(khz, &w) < 0)
		return -EINVAL;
	uint32_t ctl1 = rd(DPLL_CTRL1) & ~(0x3fu << (pll * 6));
	wr(DPLL_CTRL1, ctl1 | (DPLL_CTRL1_OVERRIDE | DPLL_CTRL1_HDMI_MODE) << (pll * 6));
	wr(DPLL_CFGCR1(pll), w.cfgcr1);
	wr(DPLL_CFGCR2(pll), w.cfgcr2);
	(void)rd(DPLL_CFGCR2(pll));
	wr(DPLL_ENABLE(pll), rd(DPLL_ENABLE(pll)) | DPLL_ENABLE_BIT);
	if (!wait_for(DPLL_STATUS, DPLL_LOCK(pll), DPLL_LOCK(pll), 5)) {
		wr(DPLL_ENABLE(pll), rd(DPLL_ENABLE(pll)) & ~DPLL_ENABLE_BIT);
		return -ETIMEDOUT;
	}
	uint32_t ctl2 = rd(DPLL_CTRL2) & ~(DPLL_CTRL2_CLK_OFF(ddi) | DPLL_CTRL2_SEL_MASK(ddi));
	wr(DPLL_CTRL2, ctl2 | DPLL_CTRL2_SEL(pll, ddi) | DPLL_CTRL2_OVERRIDE(ddi));
	return 0;
}

static void pll_off(int pll, int ddi)
{
	wr(DPLL_CTRL2, rd(DPLL_CTRL2) | DPLL_CTRL2_CLK_OFF(ddi));
	wr(DPLL_ENABLE(pll), rd(DPLL_ENABLE(pll)) & ~DPLL_ENABLE_BIT);
}

/*
 * HDMI's levels of the DDI's signal: Skylake's and Kaby Lake's table
 * (U, H and S: Linux's _skl_trans_hdmi), of which the VBT says the
 * entry (else 8); it goes in the DDI's entry 9, HDMI's.  A third value
 * is the current's boost ("I_boost": 1, 3 or 7; 0 none).
 */
static const struct { uint32_t trans1, trans2; uint8_t iboost; } skl_hdmi[] = {
	{ 0x00000018, 0x000000ac, 0x0 }, { 0x00005012, 0x0000009d, 0x0 },
	{ 0x00007011, 0x00000088, 0x0 }, { 0x00000018, 0x000000a1, 0x0 },
	{ 0x00000018, 0x00000098, 0x0 }, { 0x00004013, 0x00000088, 0x0 },
	{ 0x80006012, 0x000000cd, 0x1 }, { 0x00000018, 0x000000df, 0x0 },
	{ 0x80003015, 0x000000cd, 0x1 }, { 0x80003015, 0x000000c0, 0x1 },
	{ 0x80000018, 0x000000c0, 0x1 },
};
#define SKL_HDMI_DEFAULT 8

static void hdmi_levels(int ddi, unsigned level)
{
	if (level >= sizeof(skl_hdmi) / sizeof(skl_hdmi[0]))
		level = SKL_HDMI_DEFAULT;
	wr(DDI_BUF_TRANS_LO(ddi, 9), skl_hdmi[level].trans1);
	wr(DDI_BUF_TRANS_HI(ddi, 9), skl_hdmi[level].trans2);
	uint32_t bmu = rd(DISPIO_CR_TX_BMU_CR0) & ~(BALANCE_LEG_MASK(ddi) | BALANCE_LEG_DISABLE(ddi));
	if (skl_hdmi[level].iboost)
		bmu |= (uint32_t)skl_hdmi[level].iboost << BALANCE_LEG_SHIFT(ddi);
	else
		bmu |= BALANCE_LEG_DISABLE(ddi);
	wr(DISPIO_CR_TX_BMU_CR0, bmu);
}

/* The transcoder's (the pipe's) timings, the mode's. */
static void timings(int pipe, const struct drm_mode_modeinfo *m)
{
	wr(HTOTAL(pipe), (uint32_t)(m->htotal - 1) << 16 | (m->hdisplay - 1));
	wr(HBLANK(pipe), (uint32_t)(m->htotal - 1) << 16 | (m->hdisplay - 1));
	wr(HSYNC(pipe), (uint32_t)(m->hsync_end - 1) << 16 | (m->hsync_start - 1));
	wr(VTOTAL(pipe), (uint32_t)(m->vtotal - 1) << 16 | (m->vdisplay - 1));
	wr(VBLANK(pipe), (uint32_t)(m->vtotal - 1) << 16 | (m->vdisplay - 1));
	wr(VSYNC(pipe), (uint32_t)(m->vsync_end - 1) << 16 | (m->vsync_start - 1));
	wr(PIPESRC(pipe), (uint32_t)(m->hdisplay - 1) << 16 | (m->vdisplay - 1));
}

int hdmi_on(int pipe, int ddi, int pll, const struct vbt_port *port,
	    const struct drm_mode_modeinfo *m)
{
	int err;
	if (m->clock > HDMI_MAX_KHZ)
		return -EINVAL;
	if ((err = ddi_power(ddi)) < 0) {
		syslog(LOG_ERR, "card0: DDI %c: no power", 'A' + ddi);
		return err;
	}
	if ((err = pll_on(pll, ddi, m->clock)) < 0) {
		syslog(LOG_ERR, "card0: DPLL %d does not lock at %u kHz", pll, m->clock);
		return err;
	}
	hdmi_levels(ddi, port ? port->hdmi_level_shift : SKL_HDMI_DEFAULT);
	wr(TRANS_CLK_SEL(pipe), TRANS_CLK_SEL_PORT(ddi));
	timings(pipe, m);
	wr(PIPECONF(pipe), 0);                  /* (progressive) */
	wr(PIPEMISC(pipe), 0);                  /* (8 bits a colour, not dithered) */
	/* The line's time, in eighths of a microsecond, for the watermarks. */
	wr(WM_LINETIME(pipe), (uint32_t)(((uint64_t)m->htotal * 8000 + m->clock / 2) / m->clock) & 0x1ff);
	wr(TRANS_DDI_FUNC_CTL(pipe), DDI_FUNC_ENABLE | (uint32_t)ddi << 28 | DDI_FUNC_MODE_DVI |
		(m->flags & DRM_MODE_FLAG_PHSYNC ? DDI_FUNC_PHSYNC : 0) |
		(m->flags & DRM_MODE_FLAG_PVSYNC ? DDI_FUNC_PVSYNC : 0));
	wr(PIPECONF(pipe), PIPECONF_ENABLE);
	if (!wait_for(PIPECONF(pipe), PIPECONF_STATE, PIPECONF_STATE, 50))
		syslog(LOG_WARNING, "card0: pipe %c does not start", 'A' + pipe);
	wr(DDI_BUF_CTL(ddi), DDI_BUF_ENABLE | (port && port->lane_reversal ? DDI_BUF_REVERSAL : 0));
	usleep(600);                            /* (Gen 9: 518 us, then it is sending) */
	return 0;
}

void hdmi_off(int pipe, int ddi, int pll)
{
	wr(PIPECONF(pipe), 0);
	if (!wait_for(PIPECONF(pipe), PIPECONF_STATE, 0, 100))
		syslog(LOG_WARNING, "card0: pipe %c does not stop", 'A' + pipe);
	wr(TRANS_DDI_FUNC_CTL(pipe), 0);
	wr(DDI_BUF_CTL(ddi), 0);
	wait_for(DDI_BUF_CTL(ddi), DDI_BUF_IDLE, DDI_BUF_IDLE, 10);
	wr(TRANS_CLK_SEL(pipe), 0);
	pll_off(pll, ddi);
}

/* ------------------------------------------------------- DisplayPort */

/*
 * DisplayPort's levels of the DDI's signal, an entry for each of the
 * swings and pre-emphases training may ask for (dp_level): Kaby Lake's
 * tables (Linux's _kbl_trans_dp, _kbl_u_trans_dp, _kbl_y_trans_dp: H
 * and S, U, Y), in the DDI's entries 0 to 8.  Skylake's differ a
 * little, and are not here: it takes Kaby Lake H's.
 */
struct buf_trans {
	uint32_t trans1, trans2;
	uint8_t iboost;
};

static const struct buf_trans kbl_dp[9] = {
	{ 0x00002016, 0x000000a0, 0x0 }, { 0x00005012, 0x0000009b, 0x0 },
	{ 0x00007011, 0x00000088, 0x0 }, { 0x80009010, 0x000000c0, 0x1 },
	{ 0x00002016, 0x0000009b, 0x0 }, { 0x00005012, 0x00000088, 0x0 },
	{ 0x80007011, 0x000000c0, 0x1 }, { 0x00002016, 0x00000097, 0x0 },
	{ 0x80005012, 0x000000c0, 0x1 },
};
static const struct buf_trans kbl_u_dp[9] = {
	{ 0x0000201b, 0x000000a1, 0x0 }, { 0x00005012, 0x00000088, 0x0 },
	{ 0x80007011, 0x000000cd, 0x3 }, { 0x80009010, 0x000000c0, 0x3 },
	{ 0x0000201b, 0x0000009d, 0x0 }, { 0x80005012, 0x000000c0, 0x3 },
	{ 0x80007011, 0x000000c0, 0x3 }, { 0x00002016, 0x0000004f, 0x0 },
	{ 0x80005012, 0x000000c0, 0x3 },
};
static const struct buf_trans kbl_y_dp[9] = {
	{ 0x00001017, 0x000000a1, 0x0 }, { 0x00005012, 0x00000088, 0x0 },
	{ 0x80007011, 0x000000cd, 0x3 }, { 0x8000800f, 0x000000c0, 0x3 },
	{ 0x00001017, 0x0000009d, 0x0 }, { 0x80005012, 0x000000c0, 0x3 },
	{ 0x80007011, 0x000000c0, 0x3 }, { 0x00001017, 0x0000004c, 0x0 },
	{ 0x80005012, 0x000000c0, 0x3 },
};

/* Kaby Lake's U and Y parts (Linux's lists of their IDs); the rest take H and S's. */
static const struct buf_trans *dp_table(void)
{
	switch (i915_dev.device) {
	case 0x590e: case 0x5915: case 0x591e:
		return kbl_y_dp;
	case 0x5906: case 0x5913: case 0x5916: case 0x5921: case 0x5926: case 0x5927:
		return kbl_u_dp;
	default:
		return kbl_dp;
	}
}

static void boost(int ddi, uint8_t iboost)
{
	uint32_t bmu = rd(DISPIO_CR_TX_BMU_CR0) & ~(BALANCE_LEG_MASK(ddi) | BALANCE_LEG_DISABLE(ddi));
	bmu |= iboost ? (uint32_t)iboost << BALANCE_LEG_SHIFT(ddi) : BALANCE_LEG_DISABLE(ddi);
	wr(DISPIO_CR_TX_BMU_CR0, bmu);
}

/* DPCD's registers. */
#define DPCD_MAX_LINK_RATE      0x001
#define DPCD_MAX_LANE_COUNT     0x002
#define  DPCD_ENHANCED_FRAME    0x80
#define DPCD_AUX_RD_INTERVAL    0x00e
#define DPCD_LINK_BW_SET        0x100
#define DPCD_TRAINING_PATTERN   0x102
#define  DPCD_TP1               0x21    /* (scrambling off, while training) */
#define  DPCD_TP2               0x22
#define DPCD_TRAINING_LANE0     0x103
#define DPCD_DOWNSPREAD_CTRL    0x107
#define DPCD_LANE0_1_STATUS     0x202
#define  LANE_CR_DONE           0x1
#define  LANE_EQ_DONE           0x2
#define  LANE_SYMBOL_LOCKED     0x4
#define  INTERLANE_ALIGN_DONE   0x1     /* (DPCD 0x204's) */
#define DPCD_SET_POWER          0x600

/*
 * A swing (0 to 2: 3 is eDP's alone) and pre-emphasis: its entry of
 * the table, as Linux's index_to_dp_signal_levels has them.  The most
 * pre-emphasis each swing may have.
 */
static const uint8_t pe_max[3] = { 3, 2, 1 };

static unsigned dp_level(unsigned vs, unsigned pe)
{
	return vs == 0 ? pe : vs == 1 ? 4 + pe : 7 + pe;
}

/* The source's levels, and the display told them (its lanes' TRAINING_LANEx_SET). */
static int dp_levels(int ddi, int lanes, unsigned vs, unsigned pe, uint8_t pattern)
{
	const struct buf_trans *t = &dp_table()[dp_level(vs, pe)];
	wr(DDI_BUF_CTL(ddi), (rd(DDI_BUF_CTL(ddi)) & ~DDI_BUF_EMP_MASK) |
			     DDI_BUF_TRANS_SELECT(dp_level(vs, pe)));
	boost(ddi, t->iboost);
	uint8_t set[5] = { pattern };
	for (int l = 0; l < lanes; l++)
		set[1 + l] = vs | (vs == 2 ? 0x04 : 0) | pe << 3 | (pe == pe_max[vs] ? 0x20 : 0);
	return dp_dpcd_write(ddi, DPCD_TRAINING_PATTERN, set, 1 + lanes) < 0 ? -EIO : 0;
}

/* The lanes' status: each lane's bits all there (and aligned, if align). */
static bool dp_lanes_ok(const uint8_t *st, int lanes, uint8_t bits, bool align)
{
	for (int l = 0; l < lanes; l++)
		if (((st[l / 2] >> (4 * (l % 2))) & bits) != bits)
			return false;
	return !align || (st[2] & INTERLANE_ALIGN_DONE);
}

/* What the display asks for next: the most any lane asks, within what may be. */
static void dp_adjust(const uint8_t *st, int lanes, unsigned *vs, unsigned *pe)
{
	unsigned v = 0, p = 0;
	for (int l = 0; l < lanes; l++) {
		uint8_t adj = st[4 + l / 2] >> (4 * (l % 2));
		v = (adj & 3) > v ? adj & 3 : v;
		p = ((adj >> 2) & 3) > p ? (adj >> 2) & 3 : p;
	}
	*vs = v > 2 ? 2 : v;
	*pe = p > pe_max[*vs] ? pe_max[*vs] : p;
}

static void tp(int ddi, uint32_t pattern)
{
	wr(DP_TP_CTL(ddi), (rd(DP_TP_CTL(ddi)) & ~DP_TP_TRAIN_MASK) | pattern);
}

/*
 * Train the link (DisplayPort's spec, 3.5.1): clock recovery with
 * pattern 1, at the levels the display asks for, then equalization
 * with pattern 2, each tried a few times; then the link is the
 * transcoder's (the normal pattern).  0, or -EIO.
 */
static int dp_train(int ddi, int lanes, unsigned cr_us, unsigned eq_us)
{
	unsigned vs = 0, pe = 0, same = 0;
	uint8_t st[6];
	int err = dp_levels(ddi, lanes, vs, pe, DPCD_TP1);
	for (int i = 0; !err && i < 40; i++) {
		usleep(cr_us);
		if (dp_dpcd_read(ddi, DPCD_LANE0_1_STATUS, st, 6) < 0)
			return -EIO;
		if (dp_lanes_ok(st, lanes, LANE_CR_DONE, false))
			break;
		unsigned v = vs, p = pe;
		dp_adjust(st, lanes, &vs, &pe);
		syslog(LOG_DEBUG, "card0: DDI %c: clock recovery: %02x %02x, asks %u/%u",
		       'A' + ddi, st[0], st[1], vs, pe);
		if (v == vs && p == pe) {
			if (++same == 5)
				err = -EIO;
		} else {
			same = 0;
		}
		if (!err)
			err = dp_levels(ddi, lanes, vs, pe, DPCD_TP1);
	}
	if (err || !dp_lanes_ok(st, lanes, LANE_CR_DONE, false)) {
		syslog(LOG_ERR, "card0: DDI %c: the link's clock is not recovered", 'A' + ddi);
		return -EIO;
	}

	tp(ddi, DP_TP_PAT2);
	err = dp_levels(ddi, lanes, vs, pe, DPCD_TP2);
	for (int i = 0; !err && i < 5; i++) {
		usleep(eq_us);
		if (dp_dpcd_read(ddi, DPCD_LANE0_1_STATUS, st, 6) < 0)
			return -EIO;
		if (!dp_lanes_ok(st, lanes, LANE_CR_DONE, false))
			break;
		if (dp_lanes_ok(st, lanes, LANE_CR_DONE | LANE_EQ_DONE | LANE_SYMBOL_LOCKED, true)) {
			/* (Idle, until it is sent, then the transcoder's: as Linux.) */
			tp(ddi, DP_TP_IDLE);
			if (!wait_for(DP_TP_STATUS(ddi), DP_TP_IDLE_DONE, DP_TP_IDLE_DONE, 2))
				syslog(LOG_WARNING, "card0: DDI %c: the idle pattern is not sent",
				       'A' + ddi);
			dp_dpcd_write(ddi, DPCD_TRAINING_PATTERN, &(uint8_t){ 0 }, 1);
			tp(ddi, DP_TP_NORMAL);
			syslog(LOG_INFO, "card0: DDI %c: link trained (swing %u, pre-emphasis %u)",
			       'A' + ddi, vs, pe);
			return 0;
		}
		dp_adjust(st, lanes, &vs, &pe);
		syslog(LOG_DEBUG, "card0: DDI %c: equalization: %02x %02x %02x, asks %u/%u",
		       'A' + ddi, st[0], st[1], st[2], vs, pe);
		err = dp_levels(ddi, lanes, vs, pe, DPCD_TP2);
	}
	syslog(LOG_ERR, "card0: DDI %c: the link does not equalize (%02x %02x %02x)", 'A' + ddi,
	       st[0], st[1], st[2]);
	return -EIO;
}

/* DPLL_CTRL1's codes of DisplayPort's link rates (the port's clock, in kHz). */
static int dp_rate_code(uint32_t link_khz)
{
	static const uint32_t rates[6] = { 540000, 270000, 162000, 324000, 216000, 432000 };
	for (int i = 0; i < 6; i++)
		if (rates[i] == link_khz)
			return i;
	return -1;
}

/*
 * m/n, as the transcoder has them: n a power of two, the least as big
 * as n, at most 2^23 (as Linux's compute_m_n; the firmware's are so).
 */
static void m_n(uint64_t m, uint64_t n, uint32_t *rm, uint32_t *rn)
{
	uint64_t p = 1;
	while (p < n && p < 0x800000)
		p <<= 1;
	*rn = (uint32_t)p;
	*rm = (uint32_t)(m * p / n);
}

int dp_on(int pipe, int ddi, int pll, int lanes, uint32_t link_khz, bool enhanced,
	  const struct drm_mode_modeinfo *m)
{
	int code = dp_rate_code(link_khz), err;
	if (code < 0 || (uint64_t)m->clock * 24 > (uint64_t)link_khz * lanes * 8)
		return -EINVAL;
	if ((err = ddi_power(ddi)) < 0) {
		syslog(LOG_ERR, "card0: DDI %c: no power", 'A' + ddi);
		return err;
	}

	/* The DPLL at the link's rate (DisplayPort's: no dividers to sum). */
	uint32_t ctl1 = rd(DPLL_CTRL1) & ~(0x3fu << (pll * 6));
	wr(DPLL_CTRL1, ctl1 | (DPLL_CTRL1_OVERRIDE | (uint32_t)code << 1) << (pll * 6));
	(void)rd(DPLL_CTRL1);
	wr(DPLL_ENABLE(pll), rd(DPLL_ENABLE(pll)) | DPLL_ENABLE_BIT);
	if (!wait_for(DPLL_STATUS, DPLL_LOCK(pll), DPLL_LOCK(pll), 5)) {
		syslog(LOG_ERR, "card0: DPLL %d does not lock at %u kHz", pll, link_khz);
		return -ETIMEDOUT;
	}
	uint32_t ctl2 = rd(DPLL_CTRL2) & ~(DPLL_CTRL2_CLK_OFF(ddi) | DPLL_CTRL2_SEL_MASK(ddi));
	wr(DPLL_CTRL2, ctl2 | DPLL_CTRL2_SEL(pll, ddi) | DPLL_CTRL2_OVERRIDE(ddi));
	wr(TRANS_CLK_SEL(pipe), TRANS_CLK_SEL_PORT(ddi));

	/* The DDI's table of levels, the display awake, the link set up and trained. */
	const struct buf_trans *t = dp_table();
	for (int i = 0; i < 9; i++) {
		wr(DDI_BUF_TRANS_LO(ddi, i), t[i].trans1);
		wr(DDI_BUF_TRANS_HI(ddi, i), t[i].trans2);
	}
	/* (A display waking from D3 may take a while to answer: Linux tries thrice.) */
	for (int i = 0; i < 3 && dp_dpcd_write(ddi, DPCD_SET_POWER, &(uint8_t){ 1 }, 1) < 0; i++)
		usleep(1000);
	usleep(1000);
	uint8_t cfg[2] = { link_khz / 27000, lanes | (enhanced ? DPCD_ENHANCED_FRAME : 0) };
	uint8_t coding[2] = { 0, 1 };           /* (no spread; 8b/10b) */
	uint8_t interval = 0;
	dp_dpcd_read(ddi, DPCD_AUX_RD_INTERVAL, &interval, 1);
	interval &= 0x7f;
	if (dp_dpcd_write(ddi, DPCD_LINK_BW_SET, cfg, 2) < 0 ||
	    dp_dpcd_write(ddi, DPCD_DOWNSPREAD_CTRL, coding, 2) < 0) {
		syslog(LOG_ERR, "card0: DDI %c: the display does not take the link's settings",
		       'A' + ddi);
		return -EIO;
	}
	wr(DP_TP_CTL(ddi), DP_TP_ENABLE | DP_TP_PAT1 | (enhanced ? DP_TP_ENHANCED_FRAME : 0));
	(void)rd(DP_TP_CTL(ddi));
	wr(DDI_BUF_CTL(ddi), DDI_BUF_ENABLE | DDI_BUF_TRANS_SELECT(0) | DDI_BUF_PORT_WIDTH(lanes));
	usleep(600);                            /* (Gen 9: 518 us, then it is sending) */
	if ((err = dp_train(ddi, lanes, interval ? interval * 4000u : 100,
			    interval ? interval * 4000u : 400)) < 0)
		return err;

	/* The transcoder: timings, its M/N (pixels to the link's symbols), the pipe. */
	timings(pipe, m);
	uint32_t dm, dn, lm, ln;
	m_n((uint64_t)m->clock * 24, (uint64_t)link_khz * lanes * 8, &dm, &dn);
	m_n(m->clock, link_khz, &lm, &ln);
	wr(DATA_M(pipe), DATA_M_TU(64) | dm);
	wr(DATA_N(pipe), dn);
	wr(LINK_M(pipe), lm);
	wr(LINK_N(pipe), ln);
	wr(TRANS_MSA_MISC(pipe), MSA_SYNC_CLOCK | MSA_8_BPC);
	wr(PIPECONF(pipe), 0);
	wr(PIPEMISC(pipe), 0);
	wr(WM_LINETIME(pipe), (uint32_t)(((uint64_t)m->htotal * 8000 + m->clock / 2) / m->clock) & 0x1ff);
	wr(TRANS_DDI_FUNC_CTL(pipe), DDI_FUNC_ENABLE | (uint32_t)ddi << 28 | DDI_FUNC_MODE_DP_SST |
		DDI_FUNC_DP_WIDTH(lanes) |
		(m->flags & DRM_MODE_FLAG_PHSYNC ? DDI_FUNC_PHSYNC : 0) |
		(m->flags & DRM_MODE_FLAG_PVSYNC ? DDI_FUNC_PVSYNC : 0));
	wr(PIPECONF(pipe), PIPECONF_ENABLE);
	if (!wait_for(PIPECONF(pipe), PIPECONF_STATE, PIPECONF_STATE, 50))
		syslog(LOG_WARNING, "card0: pipe %c does not start", 'A' + pipe);

	/* Still locked, with the transcoder's data on it? */
	usleep(100000);
	uint8_t st[6] = { 0 };
	if (dp_dpcd_read(ddi, DPCD_LANE0_1_STATUS, st, 6) < 0 ||
	    !dp_lanes_ok(st, lanes, LANE_CR_DONE | LANE_EQ_DONE | LANE_SYMBOL_LOCKED, true))
		syslog(LOG_WARNING, "card0: DDI %c: the link is lost (%02x %02x %02x)", 'A' + ddi,
		       st[0], st[1], st[2]);
	return 0;
}

void dp_off(int pipe, int ddi, int pll)
{
	wr(PIPECONF(pipe), 0);
	if (!wait_for(PIPECONF(pipe), PIPECONF_STATE, 0, 100))
		syslog(LOG_WARNING, "card0: pipe %c does not stop", 'A' + pipe);
	wr(TRANS_DDI_FUNC_CTL(pipe), 0);
	wr(DDI_BUF_CTL(ddi), 0);
	wr(DP_TP_CTL(ddi), DP_TP_PAT1);
	wait_for(DDI_BUF_CTL(ddi), DDI_BUF_IDLE, DDI_BUF_IDLE, 10);
	dp_dpcd_write(ddi, DPCD_SET_POWER, &(uint8_t){ 2 }, 1);         /* (asleep) */
	wr(TRANS_CLK_SEL(pipe), 0);
	pll_off(pll, ddi);
}

/*
 * A DisplayPort display on ddi: its DPCD says it is, and its lanes and
 * link rate at most (as many as the port has: 4).  -errno if none answers.
 */
int dp_caps(int ddi, int *lanes, uint32_t *link_khz, bool *enhanced)
{
	uint8_t d[3];
	int n = dp_dpcd_read(ddi, 0, d, 3);
	if (n < 3)
		return n < 0 ? n : -EIO;
	*lanes = d[DPCD_MAX_LANE_COUNT] & 0x1f;
	*lanes = *lanes >= 4 ? 4 : *lanes >= 2 ? 2 : 1;
	*link_khz = d[DPCD_MAX_LINK_RATE] >= 0x14 ? 540000 : d[DPCD_MAX_LINK_RATE] >= 0x0a ?
		    270000 : 162000;
	*enhanced = d[DPCD_MAX_LANE_COUNT] & DPCD_ENHANCED_FRAME;
	return 0;
}
