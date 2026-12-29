/*
 * display: the graphics card's outputs, the displays on them, and their
 * modes (/dev/dri/card0, through DRM's requests, as anyone may ask).
 *
 *   display                        each output: connected or not, the
 *                                  display's maker, name and size (its
 *                                  EDID), and its modes (+: the preferred,
 *                                  the display's own; *: the one shown;
 *                                  u: the one chosen)
 *   display [-s] -m WxH[@Hz] [out]  choose an output's mode (root)
 *   display [-s] -d [out]           forget it: the preferred again
 *   display -r                      choose those /etc/display.conf says
 *
 * A mode chosen is the user's (DRM_IOCTL_INIX_USER_MODE: Linux's
 * video=), which the console shows; until the driver restarts, or with
 * -s for good: -s writes it in /etc/display.conf too, which /etc/rc
 * gives display -r at boot.  out is the first connected if not said.
 * Outputs are named as Linux's DRM names them (eDP-1, HDMI-A-1, DP-1),
 * as desktops do.
 */
#include <ctype.h>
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
#include <inix/drm.h>

#define MAX_OBJS        16
#define MAX_MODES       64
#define MAX_PROPS       16
#define CONF            "/etc/display.conf"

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
			printf("  %-11s %3u Hz %s%s%s\n", modes[m].name, modes[m].vrefresh,
			       on && same_mode(&modes[m], &cur) ? "*" : " ",
			       modes[m].type & DRM_MODE_TYPE_PREFERRED ? "+" : "",
			       modes[m].type & DRM_MODE_TYPE_USERDEF ? "u" : "");
	}
	return 0;
}

/*
 * The output named (NULL: the first connected): its connector's id, and
 * its name in buf.  0 if there is none.
 */
static uint32_t output_find(const char *want, char *buf, size_t len)
{
	uint32_t conns[MAX_OBJS];
	struct drm_mode_card_res res = { .connector_id_ptr = (uintptr_t)conns,
					 .count_connectors = MAX_OBJS };
	if (ioctl(card, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0)
		return 0;
	for (unsigned i = 0; i < res.count_connectors && i < MAX_OBJS; i++) {
		struct drm_mode_get_connector c = { .connector_id = conns[i] };
		if (ioctl(card, DRM_IOCTL_MODE_GETCONNECTOR, &c) < 0)
			continue;
		output_name(&c, buf, len);
		if (want ? strcmp(want, buf) == 0 : c.connection == 1)
			return conns[i];
	}
	return 0;
}

/* "WxH" or "WxH@Hz": false if it is neither. */
static bool parse_mode(const char *s, uint32_t *w, uint32_t *h, uint32_t *hz)
{
	char *end;
	*hz = 0;
	if (!isdigit((unsigned char)*s) || !(*w = strtoul(s, &end, 10)) || *end != 'x' ||
	    !isdigit((unsigned char)end[1]) || !(*h = strtoul(end + 1, &end, 10)))
		return false;
	if (*end == '@' && isdigit((unsigned char)end[1]))
		*hz = strtoul(end + 1, &end, 10);
	return *end == '\0';
}

/* Choose out's mode, w by h at hz (w 0: none), as text says it. */
static int user_mode(const char *out, uint32_t id, const char *text, uint32_t w, uint32_t h,
		     uint32_t hz)
{
	struct drm_inix_user_mode u = { id, w, h, hz };
	if (ioctl(card, DRM_IOCTL_INIX_USER_MODE, &u) == 0)
		return 0;
	if (errno == EINVAL)
		fprintf(stderr, "display: %s has no mode %s\n", out, text);
	else
		fprintf(stderr, "display: %s: %s\n", out, strerror(errno));
	return 1;
}

/*
 * Write /etc/display.conf with out's line made line (NULL: none), the
 * others as they were (a new file, renamed over the old).
 */
static int save(const char *out, const char *line)
{
	char old[4096] = "", buf[4096 + 64];
	size_t n = 0, len = 0;
	FILE *f = fopen(CONF, "r");
	if (f) {
		n = fread(old, 1, sizeof(old) - 1, f);
		old[n] = '\0';
		fclose(f);
	} else {
		len = snprintf(buf, sizeof(buf), "# The displays' modes (display(8)), which "
			       "/etc/rc chooses at boot:\n# an output's name, and WxH or "
			       "WxH@Hz.  display -s writes it.\n");
	}
	size_t olen = strlen(out);
	for (char *l = old, *next; *l; l = next) {
		next = strchr(l, '\n');
		next = next ? next + 1 : l + strlen(l);
		bool ours = strncmp(l, out, olen) == 0 && (l[olen] == ' ' || l[olen] == '\t');
		if (!ours && len + (next - l) < sizeof(buf)) {
			memcpy(buf + len, l, next - l);
			len += next - l;
			if (buf[len - 1] != '\n')
				buf[len++] = '\n';
		}
	}
	if (line)
		len += snprintf(buf + len, sizeof(buf) - len, "%s %s\n", out, line);
	if (len >= sizeof(buf)) {
		fprintf(stderr, "display: %s is too long\n", CONF);
		return 1;
	}
	if (!(f = fopen(CONF ".new", "w")) || fwrite(buf, 1, len, f) != len ||
	    fclose(f) != 0 || rename(CONF ".new", CONF) < 0) {
		perror("display: " CONF);
		return 1;
	}
	return 0;
}

/* display -r: the modes /etc/display.conf says. */
static int restore(void)
{
	FILE *f = fopen(CONF, "r");
	char line[256], out[64], mode[64], name[32];
	int bad = 0;
	if (!f) {
		perror("display: " CONF);
		return 1;
	}
	while (fgets(line, sizeof(line), f)) {
		uint32_t w, h, hz, id;
		if (sscanf(line, "%63s %63s", out, mode) != 2 || out[0] == '#')
			continue;
		if (!parse_mode(mode, &w, &h, &hz)) {
			fprintf(stderr, "display: %s: not a mode: %s\n", CONF, mode);
			bad = 1;
		} else if (!(id = output_find(out, name, sizeof(name)))) {
			fprintf(stderr, "display: %s: no output %s\n", CONF, out);
			bad = 1;
		} else {
			bad |= user_mode(out, id, mode, w, h, hz);
		}
	}
	fclose(f);
	return bad;
}

static int usage(void)
{
	fprintf(stderr, "usage: display\n"
		"       display [-s] -m WxH[@Hz] [output]\n"
		"       display [-s] -d [output]\n"
		"       display -r\n");
	return 2;
}

int main(int argc, char **argv)
{
	bool keep = false, forget = false, conf = false;
	const char *mode = NULL;
	int c;
	while ((c = getopt(argc, argv, "dm:rs")) != -1) {
		switch (c) {
		case 'd': forget = true; break;
		case 'm': mode = optarg; break;
		case 'r': conf = true; break;
		case 's': keep = true; break;
		default: return usage();
		}
	}
	argc -= optind;
	argv += optind;
	uint32_t w = 0, h = 0, hz = 0;
	if ((mode && forget) || (conf && (mode || forget || keep || argc)) ||
	    (keep && !mode && !forget) || (!mode && !forget && argc) || argc > 1 ||
	    (mode && !parse_mode(mode, &w, &h, &hz)))
		return usage();
	/* (For reading only: so not the master, which would take the console's screen.) */
	if ((card = open("/dev/dri/card0", O_RDONLY | O_CLOEXEC)) < 0) {
		perror("display: /dev/dri/card0");
		return 1;
	}
	if (conf)
		return restore();
	if (!mode && !forget)
		return list();

	char out[32];
	uint32_t id = output_find(argc ? argv[0] : NULL, out, sizeof(out));
	if (!id) {
		fprintf(stderr, argc ? "display: no output %s\n" : "display: no display is "
			"connected\n", argc ? argv[0] : "");
		return 1;
	}
	if (user_mode(out, id, mode, w, h, hz))
		return 1;
	return keep ? save(out, forget ? NULL : mode) : 0;
}
