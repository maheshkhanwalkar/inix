/*
 * hda: Intel High Definition Audio.  See hda.c.
 */
#ifndef _HDA_H_
#define _HDA_H_

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <inix/pci.h>
#include "hdareg.h"

#define MAX_CODECS 15                   /* (the addresses STATESTS has bits for) */
#define MAX_CONN   32                   /* connections we keep of a widget */
#define MAX_PATH   6                    /* widgets from a pin to its converter */
#define MAX_PATHS  8                    /* outputs used of a codec */

/* A widget: a node of a codec's audio function group. */
struct widget {
	uint8_t nid;
	uint8_t type;                   /* WT_* */
	uint32_t caps;                  /* P_WIDGET_CAPS */
	uint32_t pincaps;               /* P_PIN_CAPS (pins) */
	uint32_t config;                /* V_GET_CONFIG (pins) */
	uint32_t inamp, outamp;         /* amplifiers' capabilities (the group's, unless overridden) */
	uint32_t pcm;                   /* sizes and rates (DACs and ADCs; likewise) */
	uint8_t nconn;
	uint8_t conn[MAX_CONN];         /* the nodes it takes its input from */
};

/*
 * How a pin is reached from a converter: node[0] the pin, node[n - 1]
 * the DAC, each taking its input from the next, through its
 * connection index sel[i] (of node[i]'s list).  Its volume is the
 * output amplifier nearest the DAC that has steps, its mute the
 * nearest that can mute (0: none).
 */
struct path {
	unsigned n;
	uint8_t node[MAX_PATH];
	uint8_t sel[MAX_PATH];
	uint8_t vol, mute;
	uint32_t vol_caps, mute_caps;   /* their amplifiers' capabilities */
	bool jack;                      /* a jack that says when something is plugged in */
	bool present;                   /* ... and something is */
};

struct codec {
	unsigned cad;                   /* its address on the link */
	uint32_t vendor;                /* vendor in 31:16, device in 15:0 */
	uint32_t revision, subsystem;
	unsigned afg;                   /* its audio function group (0: none: a modem's) */
	uint32_t afg_pcm, afg_inamp, afg_outamp, afg_gpio;
	unsigned start, nwidgets;       /* the group's nodes */
	struct widget *w;
	unsigned nout;
	struct path out[MAX_PATHS];     /* the outputs: speakers, headphones, line out */
};

/* A stream: a descriptor of the controller's, and its BDL (the caller's buffer, in pieces). */
#define MAX_BDL 256
struct stream {
	unsigned index;                 /* the descriptor's number (its bit in INTCTL) */
	unsigned sd;                    /* its registers (offset) */
	unsigned tag;                   /* its number on the link (1-15) */
	struct bdl_entry *bdl;
	uint64_t bdl_pa;
	unsigned nbdl;                  /* entries */
	size_t size;                    /* the buffer's bytes */
};

struct hda {
	struct pci_dev pci;
	int index;                      /* hda0, ... */
	volatile uint8_t *regs;
	volatile uint32_t *corb;        /* commands */
	volatile struct rirb_entry {    /* responses */
		uint32_t resp;
		uint32_t ext;           /* 3:0 the codec, 4 unsolicited */
	} *rirb;
	unsigned corb_n, rirb_n;        /* entries */
	unsigned corb_wp, rirb_rp;
	unsigned nstreams;
	uint16_t codecs_present;        /* STATESTS after the reset */
	struct codec codecs[MAX_CODECS];
	struct {                        /* unsolicited responses, to be seen to */
		uint32_t resp;
		uint8_t cad;
	} unsol[16];
	unsigned nunsol;
};
#define RIRB_UNSOL (1u << 4)

static inline uint8_t rd8(struct hda *h, unsigned r) { return *(volatile uint8_t *)(h->regs + r); }
static inline uint16_t rd16(struct hda *h, unsigned r) { return *(volatile uint16_t *)(h->regs + r); }
static inline uint32_t rd32(struct hda *h, unsigned r) { return *(volatile uint32_t *)(h->regs + r); }
static inline void wr8(struct hda *h, unsigned r, uint8_t v) { *(volatile uint8_t *)(h->regs + r) = v; }
static inline void wr16(struct hda *h, unsigned r, uint16_t v) { *(volatile uint16_t *)(h->regs + r) = v; }
static inline void wr32(struct hda *h, unsigned r, uint32_t v) { *(volatile uint32_t *)(h->regs + r) = v; }

/* hda.c */
#define MS 1000000ull                   /* (sys_clock and sys_sleep count nanoseconds) */
int hda_cmd(struct hda *h, uint32_t cmd, uint32_t *resp);
void hda_rirb_poll(struct hda *h);
bool intel_skl_plus(const struct pci_dev *d);
uint32_t hda_get(struct hda *h, unsigned cad, unsigned nid, uint32_t verb);
void hda_set(struct hda *h, unsigned cad, unsigned nid, uint32_t verb);
bool hda_wait8(struct hda *h, unsigned r, uint8_t mask, uint8_t want, uint64_t timeout);

/* codec.c */
bool codec_probe(struct hda *h, struct codec *c);
void codec_dump(const struct codec *c, FILE *f);
const char *codec_name(const struct codec *c);
void codec_find_outputs(struct codec *c);
void codec_enable_output(struct hda *h, struct codec *c, const struct path *p);
void codec_attach(struct hda *h, struct codec *c, const struct path *p, unsigned tag, uint16_t fmt);
void codec_detach(struct hda *h, struct codec *c, const struct path *p);
void codec_set_volume(struct hda *h, struct codec *c, const struct path *p,
		      const long gain[2], const bool on[2]);
void codec_pin_out(struct hda *h, struct codec *c, const struct path *p, bool on);
void codec_jack_enable(struct hda *h, struct codec *c, struct path *p, unsigned tag);
bool codec_jack_sense(struct hda *h, struct codec *c, struct path *p);
const char *codec_device(const struct codec *c, const struct path *p);
unsigned codec_pin_device(const struct codec *c, const struct path *p);
uint32_t codec_dac_pcm(const struct codec *c, const struct path *p);

/* stream.c */
bool stream_init(struct hda *h, struct stream *s, unsigned index, unsigned tag);
bool stream_set_buffer(struct stream *s, const uint64_t *pages, size_t size, size_t period);
void stream_reset(struct hda *h, struct stream *s);
void stream_start(struct hda *h, struct stream *s, uint16_t fmt);
void stream_run(struct hda *h, struct stream *s, bool run);
void stream_stop(struct hda *h, struct stream *s);
uint32_t stream_position(struct hda *h, struct stream *s);
uint8_t stream_status(struct hda *h, struct stream *s);

/*
 * The card the driver serves, /dev/snd: the first controller with an
 * output (snd.c), its control device (ctl.c), and its playback PCM
 * device (pcm.c).
 */
struct ipc_msg;
extern struct hda *card;
void snd_serve(struct hda *h, int irq) __attribute__((noreturn));

int ctl_init(struct hda *h);
int ctl_open(void **file);
void ctl_release(void *file);
long ctl_request(void *file, struct ipc_msg *req, void *buf, struct ipc_msg *reply);
void ctl_unsol(unsigned cad, uint32_t resp);
void ctl_card_name(char *id, size_t idlen, char *name, size_t namelen);

bool pcm_init(struct hda *h, unsigned index);
int pcm_open(void **file);
void pcm_release(void *file);
long pcm_request(void *file, struct ipc_msg *req, void *buf, struct ipc_msg *reply);
void pcm_interrupt(void);
uint64_t pcm_tick(void);
struct snd_pcm_info;
int pcm_info(struct snd_pcm_info *info);

#endif
