/*
 * Codecs: their audio function group's widgets, as the codec describes
 * them (parameters), and how the board's maker wired its pins (their
 * configuration defaults, set by the firmware).
 */
#include <stdlib.h>
#include <string.h>
#include <inix/sys.h>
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
	codec_find_outputs(c);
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
	for (unsigned i = 0; i < c->nout; i++) {
		const struct path *p = &c->out[i];
		fprintf(f, "  output %s:", devices[CFG_DEVICE(c->w[p->node[0] - c->start].config)]);
		for (unsigned j = 0; j < p->n; j++)
			fprintf(f, " %s%#04x", j ? "<- " : "", p->node[j]);
		fprintf(f, "\n");
	}
}

/* ------------------------------------------------------------ outputs */

static struct widget *widget(struct codec *c, unsigned nid)
{
	return nid >= c->start && nid < c->start + c->nwidgets ? &c->w[nid - c->start] : NULL;
}

/*
 * A path from p->node[p->n - 1] back to a DAC, through mixers and
 * selectors (depth first, the connection lists in order): true, with p
 * filled in, if there is one.
 */
static bool find_dac(struct codec *c, struct path *p)
{
	struct widget *w = widget(c, p->node[p->n - 1]);
	if (!w)
		return false;
	if (w->type == WT_DAC)
		return !(w->caps & WC_DIGITAL);
	if (p->n == MAX_PATH || (p->n > 1 && w->type != WT_MIXER && w->type != WT_SELECTOR))
		return false;
	for (unsigned i = 0; i < w->nconn; i++) {
		bool seen = false;
		for (unsigned j = 0; j < p->n; j++)
			seen |= p->node[j] == w->conn[i];
		if (seen)
			continue;
		p->sel[p->n - 1] = i;
		p->node[p->n++] = w->conn[i];
		if (find_dac(c, p))
			return true;
		p->n--;
	}
	return false;
}

/*
 * The outputs the board has (pins wired as speakers, headphones or line
 * out, by their configuration defaults), each with a path from a DAC:
 * into c->out, in the firmware's order (association, then sequence).
 */
void codec_find_outputs(struct codec *c)
{
	c->nout = 0;
	for (unsigned assoc = 0; assoc < 16; assoc++) {
		for (unsigned i = 0; i < c->nwidgets && c->nout < MAX_PATHS; i++) {
			struct widget *w = &c->w[i];
			unsigned dev = CFG_DEVICE(w->config);
			if (w->type != WT_PIN || !(w->pincaps & PC_OUT) ||
			    CFG_PORT(w->config) == PORT_NONE || CFG_ASSOC(w->config) != assoc ||
			    (dev != DEV_LINE_OUT && dev != DEV_SPEAKER && dev != DEV_HP_OUT) ||
			    (w->caps & WC_DIGITAL))
				continue;
			struct path *p = &c->out[c->nout];
			*p = (struct path){ .n = 1, .node = { w->nid } };
			if (!find_dac(c, p))
				continue;
			c->nout++;
			/* Its volume and mute: the output amplifiers nearest the DAC. */
			for (unsigned j = p->n; j-- > 0;) {
				struct widget *a = widget(c, p->node[j]);
				if (!(a->caps & WC_OUT_AMP))
					continue;
				if (!p->vol && AMP_STEPS(a->outamp)) {
					p->vol = a->nid;
					p->vol_caps = a->outamp;
				}
				if (!p->mute && (a->outamp & AMP_MUTE)) {
					p->mute = a->nid;
					p->mute_caps = a->outamp;
				}
			}
			/* A jack that tells (not one the firmware says cannot). */
			p->jack = (w->pincaps & PC_PRESENCE) && (w->caps & WC_UNSOL) &&
				  CFG_PORT(w->config) == 0 && !(CFG_MISC(w->config) & 1);
		}
	}
}

/* The output's kind (DEV_*), and its name. */
unsigned codec_pin_device(const struct codec *c, const struct path *p)
{
	return CFG_DEVICE(c->w[p->node[0] - c->start].config);
}

const char *codec_device(const struct codec *c, const struct path *p)
{
	return devices[codec_pin_device(c, p)];
}

/* The sizes and rates the output's DAC takes (P_PCM). */
uint32_t codec_dac_pcm(const struct codec *c, const struct path *p)
{
	return c->w[p->node[p->n - 1] - c->start].pcm;
}

/* An amplifier unmuted, at 0 dB (or its loudest, if it cannot be 0 dB). */
static void unmute(struct hda *h, struct codec *c, unsigned nid, uint32_t dir, unsigned index, uint32_t caps)
{
	unsigned gain = AMP_OFFSET(caps) <= AMP_STEPS(caps) ? AMP_OFFSET(caps) : AMP_STEPS(caps);
	hda_set(h, c->cad, nid, V_SET_AMP | dir | AMP_SET_LEFT | AMP_SET_RIGHT |
	    AMP_SET_INDEX(index) | gain);
}

/* Switch on what is along an output's path: power, connections, amplifiers, the pin. */
void codec_enable_output(struct hda *h, struct codec *c, const struct path *p)
{
	hda_set(h, c->cad, c->afg, V_SET_POWER | 0);
	for (unsigned i = 0; i < p->n; i++) {
		struct widget *w = widget(c, p->node[i]);
		if (w->caps & WC_POWER)
			hda_set(h, c->cad, w->nid, V_SET_POWER | 0);
		if (i + 1 < p->n) {
			/* Its input from the next: chosen (a pin's, a selector's), or unmuted (a mixer's). */
			if (w->type == WT_MIXER) {
				if (w->caps & WC_IN_AMP)
					unmute(h, c, w->nid, AMP_SET_IN, p->sel[i], w->inamp);
			} else if (w->nconn > 1) {
				hda_set(h, c->cad, w->nid, V_SET_CONN_SEL | p->sel[i]);
			}
		}
		if (w->caps & WC_OUT_AMP)
			unmute(h, c, w->nid, AMP_SET_OUT, 0, w->outamp);
	}

	struct widget *pin = widget(c, p->node[0]);
	bool hp = CFG_DEVICE(pin->config) == DEV_HP_OUT && (pin->pincaps & PC_HP_DRIVE);
	hda_set(h, c->cad, pin->nid, V_SET_PIN_CTL | PIN_OUT_EN | (hp ? PIN_HP_EN : 0));
	if (pin->pincaps & PC_EAPD)
		hda_set(h, c->cad, pin->nid, V_SET_EAPD | EAPD_ON);
}

/* The path's DAC plays stream 'tag', of format fmt. */
void codec_attach(struct hda *h, struct codec *c, const struct path *p, unsigned tag, uint16_t fmt)
{
	unsigned dac = p->node[p->n - 1];
	hda_set(h, c->cad, dac, V_SET_FORMAT | fmt);
	hda_set(h, c->cad, dac, V_SET_STREAM | tag << 4);
}

void codec_detach(struct hda *h, struct codec *c, const struct path *p)
{
	hda_set(h, c->cad, p->node[p->n - 1], V_SET_STREAM | 0);
}

/*
 * The output's volume: gain[] steps of its volume amplifier, left and
 * right, and on[] (false: muted).  A volume amplifier that cannot mute
 * goes to its lowest step instead, unless another one mutes.
 */
void codec_set_volume(struct hda *h, struct codec *c, const struct path *p,
		      const long gain[2], const bool on[2])
{
	static const uint32_t sides[2] = { AMP_SET_LEFT, AMP_SET_RIGHT };
	for (int i = 0; i < 2; i++) {
		if (p->vol) {
			long g = gain[i] > (long)AMP_STEPS(p->vol_caps) ? AMP_STEPS(p->vol_caps) : gain[i];
			bool mute = !on[i] && (p->mute == p->vol || !p->mute);
			if (mute && p->mute != p->vol)
				g = 0;
			hda_set(h, c->cad, p->vol, V_SET_AMP | AMP_SET_OUT | sides[i] |
			    (mute && p->mute == p->vol ? AMP_MUTED : 0) | (uint32_t)g);
		}
		if (p->mute && p->mute != p->vol) {
			unsigned g = AMP_OFFSET(p->mute_caps) <= AMP_STEPS(p->mute_caps) ?
				     AMP_OFFSET(p->mute_caps) : AMP_STEPS(p->mute_caps);
			hda_set(h, c->cad, p->mute, V_SET_AMP | AMP_SET_OUT | sides[i] |
			    (on[i] ? 0 : AMP_MUTED) | g);
		}
	}
}

/* The pin driving its output or not (a speaker, while headphones are plugged in). */
void codec_pin_out(struct hda *h, struct codec *c, const struct path *p, bool on)
{
	struct widget *pin = widget(c, p->node[0]);
	bool hp = CFG_DEVICE(pin->config) == DEV_HP_OUT && (pin->pincaps & PC_HP_DRIVE);
	hda_set(h, c->cad, pin->nid, V_SET_PIN_CTL | (on ? PIN_OUT_EN | (hp ? PIN_HP_EN : 0) : 0));
}

/* Have the jack's changes come as unsolicited responses with this tag (UNSOL_TAG). */
void codec_jack_enable(struct hda *h, struct codec *c, struct path *p, unsigned tag)
{
	hda_set(h, c->cad, p->node[0], V_SET_UNSOL | UNSOL_EN | tag);
	codec_jack_sense(h, c, p);
}

/* Whether something is plugged into the jack now (into p->present too). */
bool codec_jack_sense(struct hda *h, struct codec *c, struct path *p)
{
	struct widget *pin = widget(c, p->node[0]);
	if (pin->pincaps & PC_TRIGGER) {
		hda_set(h, c->cad, pin->nid, V_SET_PIN_SENSE);
		sys_sleep(MS);          /* (sensing takes a moment) */
	}
	return p->present = hda_get(h, c->cad, pin->nid, V_GET_PIN_SENSE) & SENSE_PRESENT;
}
