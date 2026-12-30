/*
 * Codecs: their audio function group's widgets, as the codec describes
 * them (parameters), and how the board's maker wired its pins (their
 * configuration defaults, set by the firmware).
 */
#include <stdlib.h>
#include <string.h>
#include "hda.h"
#include "hdareg.h"

static uint32_t param(struct hda *h, const struct codec *c, unsigned nid, unsigned p)
{
	return hda_get(h, c->cad, nid, V_GET_PARAM | p);
}

/*
 * The nodes w takes its input from.  Each response holds four entries
 * of 8 bits (two of 16, in the long form); an entry with its top bit
 * set stands for the range from the one before it.
 */
static void conn_list(struct hda *h, const struct codec *c, struct widget *w)
{
	uint32_t len = param(h, c, w->nid, P_CONN_LEN);
	unsigned n = len & 0x7f;
	unsigned bits = len & CONN_LONG ? 16 : 8, per = 32 / bits;
	unsigned range = 1u << (bits - 1), prev = 0;

	for (unsigned i = 0; i < n; i += per) {
		uint32_t r = hda_get(h, c->cad, w->nid, V_GET_CONN_LIST | i);
		for (unsigned j = 0; j < per && i + j < n; j++) {
			unsigned e = (r >> (j * bits)) & ((1u << bits) - 1);
			unsigned nid = e & (range - 1);
			unsigned from = (e & range) && prev ? prev + 1 : nid;
			for (unsigned k = from; k <= nid && w->nconn < MAX_CONN; k++)
				w->conn[w->nconn++] = k;
			prev = nid;
		}
	}
}

/* Read the codec's audio function group and its widgets: false if it does not answer. */
bool codec_probe(struct hda *h, struct codec *c)
{
	uint32_t r;
	if (hda_cmd(h, CMD(c->cad, 0, V_GET_PARAM | P_VENDOR), &r) != 0)
		return false;
	c->vendor = r;
	c->revision = param(h, c, 0, P_REVISION);

	uint32_t nodes = param(h, c, 0, P_NODES);
	for (unsigned i = 0; i < NODES_COUNT(nodes); i++) {
		unsigned fg = NODES_START(nodes) + i;
		if ((param(h, c, fg, P_FG_TYPE) & 0xff) == FG_AUDIO) {
			c->afg = fg;
			break;
		}
	}
	if (!c->afg)
		return true;            /* a modem, say */

	c->subsystem = hda_get(h, c->cad, c->afg, V_GET_SUBSYSTEM);
	c->afg_pcm = param(h, c, c->afg, P_PCM);
	c->afg_inamp = param(h, c, c->afg, P_IN_AMP);
	c->afg_outamp = param(h, c, c->afg, P_OUT_AMP);
	c->afg_gpio = param(h, c, c->afg, P_GPIO);
	nodes = param(h, c, c->afg, P_NODES);
	c->start = NODES_START(nodes);
	c->nwidgets = NODES_COUNT(nodes);
	if (!(c->w = calloc(c->nwidgets, sizeof(*c->w))))
		return false;

	for (unsigned i = 0; i < c->nwidgets; i++) {
		struct widget *w = &c->w[i];
		w->nid = c->start + i;
		w->caps = param(h, c, w->nid, P_WIDGET_CAPS);
		w->type = WC_TYPE(w->caps);
		w->inamp = w->caps & WC_AMP_OVERRIDE ? param(h, c, w->nid, P_IN_AMP) : c->afg_inamp;
		w->outamp = w->caps & WC_AMP_OVERRIDE ? param(h, c, w->nid, P_OUT_AMP) : c->afg_outamp;
		if (w->type == WT_DAC || w->type == WT_ADC)
			w->pcm = w->caps & WC_FMT_OVERRIDE ? param(h, c, w->nid, P_PCM) : c->afg_pcm;
		if (w->type == WT_PIN) {
			w->pincaps = param(h, c, w->nid, P_PIN_CAPS);
			w->config = hda_get(h, c->cad, w->nid, V_GET_CONFIG);
		}
		if (w->caps & WC_CONN_LIST)
			conn_list(h, c, w);
	}
	return true;
}

/* "Realtek ALC256", "Intel 280b", ... */
const char *codec_name(const struct codec *c)
{
	static const struct { uint16_t id; const char *name; } vendors[] = {
		{ 0x1002, "AMD" }, { 0x1013, "Cirrus Logic" }, { 0x10de, "NVIDIA" },
		{ 0x10ec, "Realtek" }, { 0x1106, "VIA" }, { 0x111d, "IDT" },
		{ 0x11d4, "Analog Devices" }, { 0x14f1, "Conexant" }, { 0x1af4, "QEMU" },
		{ 0x434d, "C-Media" }, { 0x8086, "Intel" }, { 0x8384, "SigmaTel" },
	};
	static char buf[48];
	unsigned vid = c->vendor >> 16, did = c->vendor & 0xffff;
	const char *v = NULL;

	for (size_t i = 0; i < sizeof(vendors) / sizeof(vendors[0]); i++)
		if (vendors[i].id == vid)
			v = vendors[i].name;
	if (vid == 0x10ec)
		snprintf(buf, sizeof(buf), "Realtek ALC%x", did);
	else if (v)
		snprintf(buf, sizeof(buf), "%s %04x", v, did);
	else
		snprintf(buf, sizeof(buf), "%04x %04x", vid, did);
	return buf;
}

static const char *const types[16] = {
	"DAC", "ADC", "mixer", "selector", "pin", "power", "knob", "beep",
	[15] = "vendor",
};
static const char *const devices[16] = {
	"line out", "speaker", "headphones", "CD", "S/PDIF out", "digital out",
	"modem line", "modem handset", "line in", "aux", "mic", "telephony",
	"S/PDIF in", "digital in", "?", "other",
};
static const char *const ports[4] = { "jack", "none", "built in", "jack and built in" };
static const char *const colors[16] = {
	"", "black", "grey", "blue", "green", "red", "orange", "yellow",
	"purple", "pink", "?", "?", "?", "?", "white", "other",
};

/* Sample sizes and rates (P_PCM). */
static void print_pcm(FILE *f, uint32_t pcm)
{
	static const unsigned rates[] = {
		8000, 11025, 16000, 22050, 32000, 44100, 48000, 88200, 96000,
		176400, 192000, 384000,
	};
	static const unsigned sizes[] = { 8, 16, 20, 24, 32 };
	const char *sep = " ";

	for (int i = 0; i < 5; i++)
		if (pcm & (1u << (16 + i))) {
			fprintf(f, "%s%u", sep, sizes[i]);
			sep = "/";
		}
	fprintf(f, " bits,");
	for (int i = 0; i < 12; i++)
		if (pcm & (1u << i))
			fprintf(f, " %u", rates[i]);
	fprintf(f, " Hz");
}

static void print_amp(FILE *f, const char *what, uint32_t amp)
{
	unsigned steps = AMP_STEPS(amp), size = AMP_STEP_SIZE(amp) + 1;
	fprintf(f, " %s:", what);
	if (steps)
		fprintf(f, "%d..%+d dB",
		    -(int)(AMP_OFFSET(amp) * size) / 4,
		    (int)((steps - AMP_OFFSET(amp)) * size) / 4);
	if (amp & AMP_MUTE)
		fprintf(f, "%smute", steps ? "," : "");
}

/* Everything we know of the codec, a line a widget. */
void codec_dump(const struct codec *c, FILE *f)
{
	fprintf(f, "codec %u: %s, vendor %08x revision %08x subsystem %08x\n",
	    c->cad, codec_name(c), c->vendor, c->revision, c->subsystem);
	if (!c->afg) {
		fprintf(f, "  no audio function group\n");
		return;
	}
	fprintf(f, "  audio function group %#x: nodes %#x..%#x, GPIOs %u,",
	    c->afg, c->start, c->start + c->nwidgets - 1, c->afg_gpio & 0xff);
	print_pcm(f, c->afg_pcm);
	fprintf(f, "\n");

	for (unsigned i = 0; i < c->nwidgets; i++) {
		const struct widget *w = &c->w[i];
		const char *type = types[w->type] ? types[w->type] : "?";

		fprintf(f, "  %#04x %-8s%s%s", w->nid, type,
		    w->caps & WC_STEREO ? " stereo" : "",
		    w->caps & WC_DIGITAL ? " digital" : "");
		if (w->type == WT_PIN) {
			uint32_t cfg = w->config;
			fprintf(f, " [%s", ports[CFG_PORT(cfg)]);
			if (CFG_PORT(cfg) != PORT_NONE)
				fprintf(f, ", %s%s%s, location %#x, assoc %u.%u",
				    devices[CFG_DEVICE(cfg)], *colors[CFG_COLOR(cfg)] ? ", " : "",
				    colors[CFG_COLOR(cfg)], CFG_LOCATION(cfg), CFG_ASSOC(cfg),
				    CFG_SEQ(cfg));
			fprintf(f, "] config %08x caps%s%s%s%s%s%s%s", cfg,
			    w->pincaps & PC_OUT ? " out" : "",
			    w->pincaps & PC_IN ? " in" : "",
			    w->pincaps & PC_HP_DRIVE ? " hp" : "",
			    w->pincaps & PC_PRESENCE ? " detect" : "",
			    w->pincaps & PC_EAPD ? " eapd" : "",
			    w->pincaps & PC_HDMI ? " hdmi" : "",
			    w->pincaps & PC_DP ? " dp" : "");
		}
		if (w->type == WT_DAC || w->type == WT_ADC)
			print_pcm(f, w->pcm);
		if (w->caps & WC_IN_AMP)
			print_amp(f, "in", w->inamp);
		if (w->caps & WC_OUT_AMP)
			print_amp(f, "out", w->outamp);
		if (w->nconn) {
			fprintf(f, " <-");
			for (unsigned j = 0; j < w->nconn; j++)
				fprintf(f, " %#04x", w->conn[j]);
		}
		fprintf(f, "\n");
	}
}
