/*
 * The VBT (Video BIOS Table): how the board is wired, which the
 * firmware leaves in the GPU's OpRegion (the pci server copies it:
 * PCI_VBT).  Its layout is Intel's; the offsets here follow Linux's
 * intel_vbt_defs.h (MIT licensed, as i915 is).
 *
 * A header ("$VBT"), then the BDB ("BIOS_DATA_BLOCK "): blocks of an
 * id, a size and data.  Of them we read:
 *  - 2, general definitions: the child devices, one for each output
 *    the board has: its port (DVO_PORT_*), what it carries (eDP,
 *    DisplayPort, HDMI), its AUX channel and DDC pins, a USB-C port's;
 *  - 40, the panel's options: which of 16 panels' entries is this one's;
 *  - 27, eDP: each panel's power sequence (the delays its spec wants
 *    between power, link and backlight);
 *  - 43, the backlight: each panel's PWM frequency, and its least.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include "i915.h"

#define BDB_GENERAL_DEFINITIONS 2
#define BDB_EDP                 27
#define BDB_LVDS_OPTIONS        40
#define BDB_LVDS_BACKLIGHT      43

/* A child device's device_type bits. */
#define DEVICE_TYPE_INTERNAL_CONNECTOR  (1u << 12)
#define DEVICE_TYPE_NOT_HDMI_OUTPUT     (1u << 11)
#define DEVICE_TYPE_TMDS_DVI_SIGNALING  (1u << 4)
#define DEVICE_TYPE_DISPLAYPORT_OUTPUT  (1u << 2)

/* Its port, DVO_PORT_*: HDMI A to D, then others, DP B to D, DP A, E. */
static int ddi_of(uint8_t dvo_port)
{
	switch (dvo_port) {
	case 0: case 10: return 0;              /* HDMI A, DP A */
	case 1: case 7: return 1;               /* HDMI B, DP B */
	case 2: case 8: return 2;
	case 3: case 9: return 3;
	case 11: case 12: return 4;             /* DP E, HDMI E */
	default: return -1;
	}
}

static uint16_t u16at(const uint8_t *p)
{
	return p[0] | p[1] << 8;
}

/* Block id of the BDB, and its size: NULL if it has none. */
static const uint8_t *block(const uint8_t *bdb, size_t bdb_len, uint8_t id, size_t *size)
{
	for (size_t at = u16at(bdb + 18); at + 3 <= bdb_len;) {
		size_t n = u16at(bdb + at + 1);
		if (at + 3 + n > bdb_len)
			break;
		if (bdb[at] == id) {
			*size = n;
			return bdb + at + 3;
		}
		at += 3 + n;
	}
	return NULL;
}

static void children(struct vbt *v, const uint8_t *b, size_t size)
{
	if (size < 5)
		return;
	size_t csize = b[4];
	if (csize < 27)
		return;                 /* (older than we know) */
	for (size_t at = 5; at + csize <= size && v->nports < VBT_MAX_PORTS; at += csize) {
		const uint8_t *c = b + at;
		uint16_t type = u16at(c + 2);
		int ddi = ddi_of(c[16]);
		if (!type || ddi < 0)
			continue;
		struct vbt_port *p = &v->ports[v->nports++];
		*p = (struct vbt_port){
			.ddi = ddi,
			.edp = (type & DEVICE_TYPE_INTERNAL_CONNECTOR) &&
			       (type & DEVICE_TYPE_DISPLAYPORT_OUTPUT),
			.dp = type & DEVICE_TYPE_DISPLAYPORT_OUTPUT,
			.hdmi = (type & DEVICE_TYPE_TMDS_DVI_SIGNALING) &&
				!(type & DEVICE_TYPE_NOT_HDMI_OUTPUT),
			.ddc_pin = c[19],
			.lane_reversal = c[23] & 0x02,
			.lspcon = c[23] & 0x04,
			.aux = c[25],
			.hdmi_level_shift = c[7] & 0x1f,
			.typec = csize > 33 && (c[33] & 0x01),
		};
	}
}

void vbt_port_string(const struct vbt_port *p, char *buf, size_t len)
{
	char aux[8] = "none";
	if (p->aux >= 0x10 && p->aux <= 0x40 && !(p->aux & 0xf))
		snprintf(aux, sizeof(aux), "%c", p->aux == 0x40 ? 'A' : 'A' + (p->aux >> 4));
	snprintf(buf, len, "DDI %c: %s%s%s%s (AUX %s, DDC pin %u%s%s)", 'A' + p->ddi,
		 p->edp ? "eDP" : p->dp ? "DP" : "", !p->edp && p->dp && p->hdmi ? ", " : "",
		 !p->edp && p->hdmi ? "HDMI" : "", p->lspcon ? " (by LSPCON)" : "", aux,
		 p->ddc_pin, p->typec ? ", USB-C" : "", p->lane_reversal ? ", lanes reversed" : "");
}

int vbt_parse(const void *buf, size_t len, struct vbt *v)
{
	const uint8_t *t = buf;
	memset(v, 0, sizeof(*v));
	v->panel_type = -1;
	if (len < 0x20 || memcmp(t, "$VBT", 4) != 0)
		return -EINVAL;
	size_t off = t[0x1c] | t[0x1d] << 8 | (size_t)t[0x1e] << 16 | (size_t)t[0x1f] << 24;
	if (off + 22 > len || memcmp(t + off, "BIOS_DATA_BLOCK ", 16) != 0)
		return -EINVAL;
	const uint8_t *bdb = t + off;
	size_t bdb_len = u16at(bdb + 20);
	if (off + bdb_len > len)
		bdb_len = len - off;
	v->version = u16at(bdb + 16);

	size_t size;
	const uint8_t *b;
	if ((b = block(bdb, bdb_len, BDB_GENERAL_DEFINITIONS, &size)))
		children(v, b, size);
	if ((b = block(bdb, bdb_len, BDB_LVDS_OPTIONS, &size)) && size >= 1 && b[0] < 16)
		v->panel_type = b[0];
	if (v->panel_type >= 0 && (b = block(bdb, bdb_len, BDB_EDP, &size)) &&
	    size >= (size_t)(v->panel_type + 1) * 10) {
		const uint8_t *s = b + v->panel_type * 10;     /* (in 100 us) */
		v->edp_power = (struct vbt_power){ u16at(s), u16at(s + 2), u16at(s + 4),
						    u16at(s + 6), u16at(s + 8) };
		v->have_edp_power = true;
	}
	if (v->panel_type >= 0 && (b = block(bdb, bdb_len, BDB_LVDS_BACKLIGHT, &size)) &&
	    size >= 1 && b[0] >= 6 && size >= 1 + (size_t)(v->panel_type + 1) * b[0]) {
		const uint8_t *e = b + 1 + v->panel_type * b[0];
		v->pwm_active_low = e[0] & 0x04;
		v->pwm_hz = u16at(e + 1);
		v->min_brightness = e[3];
	}
	return 0;
}
