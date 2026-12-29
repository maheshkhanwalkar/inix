/*
 * display: the graphics card's outputs, the displays on them, and their
 * modes (/dev/dri/card0, through DRM's requests, as anyone may ask).
 *
 *   display          each output: connected or not, the display's maker,
 *                    name and size (its EDID), and its modes (+: the
 *                    preferred, the display's own; *: the one shown)
 *
 * Outputs are named as Linux's DRM names them (eDP-1, HDMI-A-1, DP-1),
 * as desktops do.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>

#define MAX_OBJS        16
#define MAX_MODES       64
#define MAX_PROPS       16

static int card;

static const char *const kinds[] = {
	"Unknown", "VGA", "DVI-I", "DVI-D", "DVI-A", "Composite", "SVIDEO", "LVDS",
	"Component", "DIN", "DP", "HDMI-A", "HDMI-B", "TV", "eDP", "Virtual", "DSI",
};

/* An output's name, as Linux's: its kind and its number among them. */
static void output_name(const struct drm_mode_get_connector *c, char *buf, size_t len)
{
	snprintf(buf, len, "%s-%u", c->connector_type < sizeof(kinds) / sizeof(kinds[0]) ?
		 kinds[c->connector_type] : "Unknown", c->connector_type_id);
}

/*
 * The display's maker and name, from its EDID (the "EDID" property): its
 * maker's three letters, its product's code, and the name its
 * descriptor of 0xfc gives.  False if it has none.
 */
static bool edid_name(const uint32_t *props, const uint64_t *values, unsigned n, char *buf,
		      size_t len)
{
	for (unsigned i = 0; i < n; i++) {
		struct drm_mode_get_property p = { .prop_id = props[i] };
		if (ioctl(card, DRM_IOCTL_MODE_GETPROPERTY, &p) < 0 || strcmp(p.name, "EDID") != 0)
			continue;
		uint8_t e[256];
		struct drm_mode_get_blob b = { .blob_id = values[i], .length = sizeof(e),
					       .data = (uintptr_t)e };
		if (ioctl(card, DRM_IOCTL_MODE_GETPROPBLOB, &b) < 0 || b.length < 128)
			return false;
		uint16_t mfg = e[8] << 8 | e[9];
		char name[14] = "";
		for (int d = 54; d < 126; d += 18) {
			if (e[d] || e[d + 1] || e[d + 3] != 0xfc)
				continue;
			int k = 0;
			while (k < 13 && e[d + 5 + k] != '\n')
				k++;
			while (k > 0 && e[d + 5 + k - 1] == ' ')
				k--;
			memcpy(name, e + d + 5, k);
			name[k] = '\0';
		}
		snprintf(buf, len, "%c%c%c %04x%s%s", '@' + ((mfg >> 10) & 0x1f),
			 '@' + ((mfg >> 5) & 0x1f), '@' + (mfg & 0x1f), e[10] | e[11] << 8,
			 name[0] ? " " : "", name);
		return true;
	}
	return false;
}

/* What the CRTC an encoder is fed by shows, if anything: its mode. */
static bool shown(uint32_t encoder_id, struct drm_mode_modeinfo *mode)
{
	struct drm_mode_get_encoder enc = { .encoder_id = encoder_id };
	if (!encoder_id || ioctl(card, DRM_IOCTL_MODE_GETENCODER, &enc) < 0 || !enc.crtc_id)
		return false;
	struct drm_mode_crtc crtc = { .crtc_id = enc.crtc_id };
	if (ioctl(card, DRM_IOCTL_MODE_GETCRTC, &crtc) < 0 || !crtc.mode_valid)
		return false;
	*mode = crtc.mode;
	return true;
}

static bool same_mode(const struct drm_mode_modeinfo *a, const struct drm_mode_modeinfo *b)
{
	return a->clock == b->clock && a->hdisplay == b->hdisplay && a->vdisplay == b->vdisplay &&
	       a->htotal == b->htotal && a->vtotal == b->vtotal;
}

static int list(void)
{
	uint32_t conns[MAX_OBJS];
	struct drm_mode_card_res res = { .connector_id_ptr = (uintptr_t)conns,
					 .count_connectors = MAX_OBJS };
	if (ioctl(card, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0) {
		perror("display: /dev/dri/card0");
		return 1;
	}
	for (unsigned i = 0; i < res.count_connectors && i < MAX_OBJS; i++) {
		static struct drm_mode_modeinfo modes[MAX_MODES];
		uint32_t props[MAX_PROPS];
		uint64_t values[MAX_PROPS];
		struct drm_mode_get_connector c = {
			.connector_id = conns[i], .modes_ptr = (uintptr_t)modes,
			.count_modes = MAX_MODES, .props_ptr = (uintptr_t)props,
			.prop_values_ptr = (uintptr_t)values, .count_props = MAX_PROPS,
		};
		char name[32], what[64];
		if (ioctl(card, DRM_IOCTL_MODE_GETCONNECTOR, &c) < 0)
			continue;
		output_name(&c, name, sizeof(name));
		if (c.connection != 1) {
			printf("%s: not connected\n", name);
			continue;
		}
		printf("%s: connected", name);
		if (edid_name(props, values, c.count_props < MAX_PROPS ? c.count_props : MAX_PROPS,
			      what, sizeof(what)))
			printf(", %s", what);
		if (c.mm_width && c.mm_height)
			printf(", %u by %u mm", c.mm_width, c.mm_height);
		printf("\n");
		struct drm_mode_modeinfo cur;
		bool on = shown(c.encoder_id, &cur);
		for (unsigned m = 0; m < c.count_modes && m < MAX_MODES; m++)
			printf("  %-11s %3u Hz %s%s\n", modes[m].name, modes[m].vrefresh,
			       on && same_mode(&modes[m], &cur) ? "*" : " ",
			       modes[m].type & DRM_MODE_TYPE_PREFERRED ? "+" : "");
	}
	return 0;
}

int main(int argc, char **argv)
{
	(void)argv;
	if (argc != 1) {
		fprintf(stderr, "usage: display\n");
		return 2;
	}
	/* (For reading only: so not the master, which would take the console's screen.) */
	if ((card = open("/dev/dri/card0", O_RDONLY | O_CLOEXEC)) < 0) {
		perror("display: /dev/dri/card0");
		return 1;
	}
	return list();
}
