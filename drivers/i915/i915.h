/*
 * i915: what the driver (i915.c) and its report (info.c) share.
 */
#ifndef _I915_H_
#define _I915_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <inix/pci.h>
#include <drm/drm_mode.h>

extern struct pci_dev i915_dev;
extern volatile uint8_t *i915_regs;     /* BAR 0: the registers, then the global GTT */
extern uint64_t i915_regs_size;

static inline uint32_t rd(uint32_t reg)
{
	return *(volatile uint32_t *)(i915_regs + reg);
}

static inline void wr(uint32_t reg, uint32_t v)
{
	*(volatile uint32_t *)(i915_regs + reg) = v;
}

/* The global GTT's entries: the second half of BAR 0. */
static inline volatile uint64_t *i915_gtt(void)
{
	return (volatile uint64_t *)(i915_regs + i915_regs_size / 2);
}

/*
 * Find the GPU and map its registers: 0, or -1 having said why (with
 * printf when 'loud', else to the log).
 */
int i915_attach(bool loud);
const char *i915_name(uint16_t id);
const char *i915_platform(uint16_t id);

/* The stolen memory's base and size; the GTT's (of entries), in bytes. */
void i915_stolen(uint32_t *base, uint64_t *size, uint64_t *gtt_size);

/* The pipe that feeds the eDP transcoder, -1 if it is off. */
int i915_edp_pipe(void);

/*
 * DisplayPort's AUX channel (aux.c), of DDI port (0: A): a request,
 * DP_AUX_NATIVE (the DPCD's) or not (I2C's, DP_AUX_I2C_MOT to keep the
 * bus), DP_AUX_READ or not; at most 16 bytes.  The bytes done, or
 * -errno (-ENXIO: refused, -ETIMEDOUT: nobody answers).
 */
#define DP_AUX_NATIVE   0x8
#define DP_AUX_I2C_MOT  0x4
#define DP_AUX_READ     0x1
int dp_aux(int port, unsigned cmd, uint32_t addr, void *buf, size_t len);
int dp_dpcd_read(int port, uint32_t addr, void *buf, size_t len);
int dp_dpcd_write(int port, uint32_t addr, const void *buf, size_t len);
/* The display's EDID (at most max bytes, of 256): its length, or -errno. */
int dp_edid(int port, uint8_t *edid, size_t max);

/*
 * HDMI's DDC, through GMBUS (gmbus.c), on the VBT's pins: len bytes
 * (at most GMBUS_MAX) of I2C device addr from register index; the
 * display's EDID (at most max bytes, 256: the first block and one
 * more).  The length, or -errno (-ENXIO: nothing answered).
 */
#define GMBUS_MAX       256
int gmbus_read(int pin, uint8_t addr, uint8_t index, void *buf, size_t len);
int hdmi_edid(int pin, uint8_t *edid, size_t max);

/* The board's wiring, from the VBT (vbt.c). */
#define VBT_MAX_PORTS   8

struct vbt_port {
	int ddi;                        /* 0: DDI A */
	bool edp, dp, hdmi;             /* what it carries */
	bool typec, lspcon;             /* a USB-C port's; HDMI 2.0 by a DP converter */
	bool lane_reversal;
	uint8_t aux;                    /* its AUX channel: 0x40 A, 0x10 B, 0x20 C, 0x30 D */
	uint8_t ddc_pin;                /* HDMI's I2C (GMBUS) pins */
	uint8_t hdmi_level_shift;       /* its signal's level, an entry of the DDI's table */
};

struct vbt_power {                      /* the panel's power sequence, in 100 us */
	uint16_t t1_t3, t8, t9, t10, t11_t12;
};

struct vbt {
	int version;
	unsigned nports;
	struct vbt_port ports[VBT_MAX_PORTS];
	int panel_type;                 /* -1: not said */
	bool have_edp_power;
	struct vbt_power edp_power;
	uint16_t pwm_hz;                /* the backlight's (0: not said) */
	uint8_t min_brightness;         /* of 255 */
	bool pwm_active_low;
};

/* The VBT pci_vbt gave: 0, or -EINVAL if it is not one. */
int vbt_parse(const void *buf, size_t len, struct vbt *v);
/* A port's description, for messages: "DDI B: DP, HDMI (AUX B, USB-C)". */
void vbt_port_string(const struct vbt_port *p, char *buf, size_t len);

/*
 * An output lit by us (modeset.c): HDMI (as DVI) on DDI ddi, from pipe
 * pipe through its transcoder, clocked by DPLL pll (1 to 3); off again.
 * The planes are the caller's.
 */
#define HDMI_MAX_KHZ    300000
int hdmi_on(int pipe, int ddi, int pll, const struct vbt_port *port,
	    const struct drm_mode_modeinfo *m);
void hdmi_off(int pipe, int ddi, int pll);
/*
 * DisplayPort (SST) likewise, the link of lanes at link_khz (its
 * port's clock: 162000, 270000, 540000) trained; what the display can
 * take (dp_caps: -errno if none answers on the AUX channel).
 */
int dp_on(int pipe, int ddi, int pll, int lanes, uint32_t link_khz, bool enhanced,
	  const struct drm_mode_modeinfo *m);
void dp_off(int pipe, int ddi, int pll);
int dp_caps(int ddi, int *lanes, uint32_t *link_khz, bool *enhanced);

/* What the GPU is and what the firmware left on the display (i915 -i). */
int i915_info(void);

#endif
