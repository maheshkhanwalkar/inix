/*
 * hda: Intel High Definition Audio.  See hda.c.
 */
#ifndef _HDA_H_
#define _HDA_H_

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <inix/pci.h>

#define MAX_CODECS 15                   /* (the addresses STATESTS has bits for) */
#define MAX_CONN   32                   /* connections we keep of a widget */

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

struct codec {
	unsigned cad;                   /* its address on the link */
	uint32_t vendor;                /* vendor in 31:16, device in 15:0 */
	uint32_t revision, subsystem;
	unsigned afg;                   /* its audio function group (0: none: a modem's) */
	uint32_t afg_pcm, afg_inamp, afg_outamp, afg_gpio;
	unsigned start, nwidgets;       /* the group's nodes */
	struct widget *w;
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
};
#define RIRB_UNSOL (1u << 4)

/* hda.c */
int hda_cmd(struct hda *h, uint32_t cmd, uint32_t *resp);
uint32_t hda_get(struct hda *h, unsigned cad, unsigned nid, uint32_t verb);

/* codec.c */
bool codec_probe(struct hda *h, struct codec *c);
void codec_dump(const struct codec *c, FILE *f);
const char *codec_name(const struct codec *c);

#endif
