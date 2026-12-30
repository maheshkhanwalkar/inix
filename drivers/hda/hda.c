/*
 * hda: Intel High Definition Audio controllers and their codecs.
 *
 * The controller is a DMA engine on a serial link (the "HD Audio
 * link") to up to 15 codecs: chips (Realtek's, Conexant's, the GPU's
 * for HDMI) that turn the samples into sound.  Software talks to a
 * codec through two rings in memory, CORB (commands: verbs addressed to
 * a node of a codec) and RIRB (their responses).  A codec is a tree of
 * nodes: function groups (its audio one) holding widgets (converters,
 * mixers, selectors, pins) wired to each other; which pins are the
 * speakers, the headphone jack and the microphone, the firmware's
 * configuration defaults tell (see codec.c).
 *
 * Started by init (with no arguments), the driver serves the first
 * controller with outputs as the system's sound card, /dev/snd, as
 * Linux's ALSA devices (snd.c): its control device (the mixer, the
 * jacks: ctl.c) and a playback PCM device (pcm.c), playing on every
 * output at once.  Its interrupts (MSI) come to a thread of its own.
 *
 * By hand, on a controller no driver has: "hda -d" prints the codecs,
 * their widgets and the paths to their outputs, and "hda -t secs" plays
 * a tone of 1 kHz on every output, through the first output stream.
 */
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>
#include <inix/fs.h>
#include <inix/pci.h>
#include <inix/sys.h>
#include "hda.h"

#define CMD_TIMEOUT     (100 * MS)
#define MAX_CONTROLLERS 4

/* Wait up to 'timeout' for (register r & mask) == want; false if it never was. */
static bool wait16(struct hda *h, unsigned r, uint16_t mask, uint16_t want, uint64_t timeout)
{
	uint64_t end = sys_clock() + timeout;
	while ((rd16(h, r) & mask) != want) {
		if (sys_clock() > end)
			return false;
		sys_sleep(10000);
	}
	return true;
}

static bool wait32(struct hda *h, unsigned r, uint32_t mask, uint32_t want, uint64_t timeout)
{
	uint64_t end = sys_clock() + timeout;
	while ((rd32(h, r) & mask) != want) {
		if (sys_clock() > end)
			return false;
		sys_sleep(10000);
	}
	return true;
}

bool hda_wait8(struct hda *h, unsigned r, uint8_t mask, uint8_t want, uint64_t timeout)
{
	uint64_t end = sys_clock() + timeout;
	while ((rd8(h, r) & mask) != want) {
		if (sys_clock() > end)
			return false;
		sys_sleep(10000);
	}
	return true;
}

/* An unsolicited response (a jack's), kept to be seen to (snd.c). */
static void unsol_keep(struct hda *h, uint32_t resp, uint32_t ext)
{
	if (h->nunsol == sizeof(h->unsol) / sizeof(h->unsol[0]))
		return;                 /* (dropped: the jack is sensed again next time) */
	h->unsol[h->nunsol].resp = resp;
	h->unsol[h->nunsol++].cad = ext & 0xf;
	fs_notify();
}

/*
 * Responses that came with no command waiting: unsolicited ones are
 * kept; others (late ones, of commands that timed out) are dropped.
 */
void hda_rirb_poll(struct hda *h)
{
	wr8(h, RIRBSTS, RIRBSTS_INTFL | RIRBSTS_OIS);
	unsigned wp = rd16(h, RIRBWP) % h->rirb_n;
	while (h->rirb_rp != wp) {
		h->rirb_rp = (h->rirb_rp + 1) % h->rirb_n;
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		uint32_t r = h->rirb[h->rirb_rp].resp, ext = h->rirb[h->rirb_rp].ext;
		if (ext & RIRB_UNSOL)
			unsol_keep(h, r, ext);
	}
}

/*
 * Send a command and wait for its response, into *resp: 0, or -ETIMEDOUT
 * if none came (no codec at that address, or a node it has not).
 */
int hda_cmd(struct hda *h, uint32_t cmd, uint32_t *resp)
{
	h->corb_wp = (h->corb_wp + 1) % h->corb_n;
	h->corb[h->corb_wp] = cmd;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);        /* the entry, then the pointer */
	wr16(h, CORBWP, h->corb_wp);

	uint64_t end = sys_clock() + CMD_TIMEOUT;
	for (;;) {
		unsigned wp = rd16(h, RIRBWP) % h->rirb_n;
		if (h->rirb_rp != wp)
			wr8(h, RIRBSTS, RIRBSTS_INTFL | RIRBSTS_OIS);
		while (h->rirb_rp != wp) {
			h->rirb_rp = (h->rirb_rp + 1) % h->rirb_n;
			__atomic_thread_fence(__ATOMIC_SEQ_CST);
			uint32_t r = h->rirb[h->rirb_rp].resp, ext = h->rirb[h->rirb_rp].ext;
			if (ext & RIRB_UNSOL) {
				unsol_keep(h, r, ext);
				continue;
			}
			*resp = r;
			return 0;
		}
		if (sys_clock() > end)
			return -ETIMEDOUT;
		sys_sleep(10000);       /* a response takes a frame or two: 21 us each */
	}
}

/* A verb's response (a parameter's, a setting's), or 0 if none came. */
uint32_t hda_get(struct hda *h, unsigned cad, unsigned nid, uint32_t verb)
{
	uint32_t r;
	return hda_cmd(h, CMD(cad, nid, verb), &r) == 0 ? r : 0;
}

/* A setting (a verb whose response says nothing). */
void hda_set(struct hda *h, unsigned cad, unsigned nid, uint32_t verb)
{
	uint32_t r;
	hda_cmd(h, CMD(cad, nid, verb), &r);
}

/* Put the function in D0 (on), as its power management capability has it. */
static void pci_power_on(struct pci_dev *d)
{
	if (!(pci_read16(d, PCI_STATUS) & PCI_STATUS_CAPS))
		return;
	unsigned p = pci_read8(d, PCI_CAP_PTR) & ~3u;
	for (int n = 0; p >= 0x40 && n < 48; n++, p = pci_read8(d, p + 1) & ~3u) {
		if (pci_read8(d, p) != PCI_CAP_PM)
			continue;
		uint16_t csr = pci_read16(d, p + PCI_PM_CSR);
		if (csr & 3) {
			pci_write16(d, p + PCI_PM_CSR, csr & ~3u);
			sys_sleep(10 * MS);     /* D3hot to D0 takes up to 10 ms */
		}
		return;
	}
}

/* Intel's controllers from Skylake's on, which gate their clock while resetting. */
bool intel_skl_plus(const struct pci_dev *d)
{
	static const uint16_t ids[] = {
		0x9d70, 0xa170,                 /* Skylake (Sunrise Point) */
		0x9d71, 0xa171, 0xa2f0,         /* Kaby Lake (Sunrise Point, Union Point) */
		0x9dc8, 0xa348, 0x02c8, 0x06c8, /* Cannon Point, Comet Lake */
		0xa3f0, 0x34c8, 0x38c8,         /* Comet Lake-V, Ice Lake */
	};
	if (d->vendor != 0x8086)
		return false;
	for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); i++)
		if (d->device == ids[i])
			return true;
	return false;
}

/*
 * Hold the controller in reset and take it out again, which resets the
 * link and its codecs; those there then ask for an address, which
 * STATESTS keeps.
 */
static bool hda_reset(struct hda *h)
{
	/* Stop what the firmware may have left running: the rings, the streams. */
	wr8(h, CORBCTL, 0);
	wr8(h, RIRBCTL, 0);
	for (unsigned i = 0; i < h->nstreams; i++) {
		unsigned sd = SD_BASE + i * SD_SIZE + SD_CTL;
		wr8(h, sd, rd8(h, sd) & ~SDCTL_RUN);
	}
	wr16(h, STATESTS, STATESTS_MASK);
	wr32(h, INTCTL, 0);

	wr32(h, GCTL, rd32(h, GCTL) & ~GCTL_CRST);
	if (!wait32(h, GCTL, GCTL_CRST, 0, 100 * MS))
		return false;
	sys_sleep(MS);                  /* the link held in reset 100 us at least */
	wr32(h, GCTL, rd32(h, GCTL) | GCTL_CRST);
	if (!wait32(h, GCTL, GCTL_CRST, GCTL_CRST, 100 * MS))
		return false;
	sys_sleep(2 * MS);              /* codecs ask for their address within 521 us */
	h->codecs_present = rd16(h, STATESTS) & STATESTS_MASK;
	return true;
}

/* A ring's size register: the largest size the controller can do; its entries. */
static unsigned ring_size(struct hda *h, unsigned reg)
{
	uint8_t v = rd8(h, reg), cap = v >> 4;
	unsigned code = cap & 4 ? 2 : cap & 2 ? 1 : cap & 1 ? 0 : v & 3;
	wr8(h, reg, (v & ~3u) | code);
	return code == 2 ? 256 : code == 1 ? 16 : 2;
}

/* The command and response rings, in one page. */
static bool rings_init(struct hda *h)
{
	uint64_t pa;
	uint8_t *page = pci_dma_alloc(&h->pci, 4096, &pa);
	if (!page) {
		syslog(LOG_ERR, "hda%d: no DMA memory", h->index);
		return false;
	}
	h->corb = (volatile uint32_t *)page;                    /* 256 entries of 4 bytes */
	h->rirb = (volatile struct rirb_entry *)(page + 2048);  /* 256 of 8 */

	h->corb_n = ring_size(h, CORBSIZE);
	wr32(h, CORBLBASE, pa);
	wr32(h, CORBUBASE, pa >> 32);
	wr16(h, CORBWP, 0);
	h->corb_wp = 0;
	/* Its read pointer reset: set the bit, see it set, clear it, see it clear. */
	wr16(h, CORBRP, CORBRP_RST);
	if (!wait16(h, CORBRP, CORBRP_RST, CORBRP_RST, MS))
		syslog(LOG_DEBUG, "hda%d: CORBRP did not show its reset", h->index);
	wr16(h, CORBRP, 0);
	if (!wait16(h, CORBRP, CORBRP_RST, 0, MS)) {
		syslog(LOG_ERR, "hda%d: CORBRP stays in reset", h->index);
		return false;
	}
	wr8(h, CORBCTL, CORBCTL_RUN);

	h->rirb_n = ring_size(h, RIRBSIZE);
	wr32(h, RIRBLBASE, pa + 2048);
	wr32(h, RIRBUBASE, (pa + 2048) >> 32);
	wr16(h, RIRBWP, RIRBWP_RST);
	h->rirb_rp = 0;
	/*
	 * A response interrupt at each response (for unsolicited ones,
	 * when the driver enables interrupts).  QEMU's controller stops
	 * after RINTCNT responses until RIRBSTS is cleared, and says so
	 * there only with it on.
	 */
	wr16(h, RINTCNT, 1);
	wr8(h, RIRBCTL, RIRBCTL_DMA | RIRBCTL_INT);
	return true;
}

static bool hda_init(struct hda *h)
{
	struct pci_dev *d = &h->pci;

	if (!(h->regs = pci_map_bar(d, 0, MAP_UNCACHED, NULL))) {
		syslog(LOG_ERR, "hda%d: no registers (BAR 0)", h->index);
		return false;
	}
	pci_power_on(d);
	pci_write16(d, PCI_COMMAND, pci_read16(d, PCI_COMMAND) | PCI_CMD_MEMORY | PCI_CMD_MASTER);
	if (d->vendor == 0x8086) {
		/* Traffic class 0 (TCSEL), as Intel's must be, and DMA snooped: cached memory. */
		pci_write32(d, PCI_TCSEL, pci_read32(d, PCI_TCSEL) & ~7u);
		uint16_t devc = pci_read16(d, PCI_DEVC);
		if (devc != 0xffff && (devc & DEVC_NOSNOOP))
			pci_write16(d, PCI_DEVC, devc & ~DEVC_NOSNOOP);
	}

	uint16_t gcap = rd16(h, GCAP);
	h->nstreams = GCAP_ISS(gcap) + GCAP_OSS(gcap) + GCAP_BSS(gcap);
	if (rd8(h, VMAJ) != 1) {
		syslog(LOG_ERR, "hda%d: version %u.%u", h->index, rd8(h, VMAJ), rd8(h, VMIN));
		return false;
	}

	bool skl = intel_skl_plus(d);
	uint32_t cg = skl ? pci_read32(d, PCI_CGCTL) : 0;
	if (skl)
		pci_write32(d, PCI_CGCTL, cg & ~CGCTL_MISCBDCGE);
	bool ok = hda_reset(h);
	if (skl)
		pci_write32(d, PCI_CGCTL, cg | CGCTL_MISCBDCGE);
	if (!ok) {
		syslog(LOG_ERR, "hda%d: the controller stays in reset", h->index);
		return false;
	}
	wr32(h, GCTL, rd32(h, GCTL) | GCTL_UNSOL);
	return rings_init(h);
}

/*
 * Play a tone of TONE_HZ on every output of h's codecs for secs: 48 kHz
 * stereo 16-bit samples, from a buffer of 0.1 s (a whole number of the
 * tone's periods) played round and round.
 */
#define TONE_HZ   1000
#define TONE_RATE 48000
static bool tone(struct hda *h, int secs)
{
	uint16_t fmt = FMT_BITS_16 | FMT_CHANNELS(2);   /* (48 kHz: base, no multiple) */
	unsigned frames = TONE_RATE / 10;
	size_t size = frames * 4;
	uint64_t pa, pages[(TONE_RATE / 10 * 4 + 4095) / 4096];
	struct stream s;

	int16_t *out = pci_dma_alloc(&h->pci, size, &pa);
	if (GCAP_OSS(rd16(h, GCAP)) == 0 || !out ||
	    !stream_init(h, &s, GCAP_ISS(rd16(h, GCAP)), 1))
		return false;
	for (size_t i = 0; i < sizeof(pages) / sizeof(pages[0]); i++)
		pages[i] = pa + i * 4096;
	stream_set_buffer(&s, pages, size, size / 2);
	for (unsigned i = 0; i < frames; i++)
		out[2 * i] = out[2 * i + 1] = 8000 * sin(2 * M_PI * TONE_HZ * i / TONE_RATE);

	unsigned n = 0;
	for (unsigned cad = 0; cad < MAX_CODECS; cad++) {
		struct codec *c = &h->codecs[cad];
		for (unsigned i = 0; c->afg && i < c->nout; i++, n++) {
			codec_enable_output(h, c, &c->out[i]);
			codec_attach(h, c, &c->out[i], s.tag, fmt);
		}
	}
	if (n == 0) {
		fprintf(stderr, "hda%d: no outputs\n", h->index);
		return false;
	}
	stream_start(h, &s, fmt);
	uint32_t first = stream_position(h, &s);
	sys_sleep(secs * 1000 * MS);
	bool moved = stream_position(h, &s) != first || first != 0;
	stream_stop(h, &s);
	for (unsigned cad = 0; cad < MAX_CODECS; cad++)
		for (unsigned i = 0; h->codecs[cad].afg && i < h->codecs[cad].nout; i++)
			codec_detach(h, &h->codecs[cad], &h->codecs[cad].out[i]);
	pci_dma_free(out, size);
	printf("hda%d: played %d s on %u outputs%s\n", h->index, secs, n,
	    moved ? "" : ", but the stream did not move");
	return moved;
}

static void usage(void)
{
	fprintf(stderr, "usage: hda [-d] [-t secs]\n");
	exit(2);
}

/* Find h's codecs (and print them, if dump; else log them): how many outputs they have. */
static unsigned probe(struct hda *h, bool dump)
{
	struct pci_dev *d = &h->pci;
	uint16_t gcap = rd16(h, GCAP);
	unsigned nout = 0;

	if (dump)
		printf("hda%d: %04x:%04x at %02x:%02x.%x, %u output, %u input, %u bidirectional streams, codecs %#x\n",
		    h->index, d->vendor, d->device, d->bus, d->dev, d->fn, GCAP_OSS(gcap),
		    GCAP_ISS(gcap), GCAP_BSS(gcap), h->codecs_present);
	for (unsigned cad = 0; cad < MAX_CODECS; cad++) {
		struct codec *c = &h->codecs[cad];
		if (!(h->codecs_present & (1u << cad)))
			continue;
		c->cad = cad;
		if (!codec_probe(h, c)) {
			syslog(LOG_WARNING, "hda%d: codec %u does not answer", h->index, cad);
			continue;
		}
		if (dump)
			codec_dump(c, stdout);
		else
			syslog(LOG_INFO, "hda%d: codec %u: %s (%08x), %u output%s", h->index, cad,
			    codec_name(c), c->vendor, c->nout, c->nout == 1 ? "" : "s");
		nout += c->afg ? c->nout : 0;
	}
	return nout;
}

/* The next controller no driver has, set up (index n), or NULL if there is none. */
static struct hda *next_controller(int n)
{
	struct pci_dev d = { 0 };
	while (pci_find_class(4, 3, -1, &d)) {  /* multimedia: HD Audio */
		struct hda *h = calloc(1, sizeof(*h));
		if (!h) {
			pci_release(&d);
			return NULL;
		}
		h->pci = d;
		h->index = n;
		if (hda_init(h))
			return h;
		pci_release(&h->pci);
		free(h);
		d = (struct pci_dev){ 0 };
	}
	return NULL;
}

/*
 * As init starts it: the first controller with outputs is the card,
 * served at /dev/snd; the others are given back.  Exits at once if
 * there is none.
 */
static int serve(void)
{
	openlog("hda", 0, LOG_DAEMON);
	for (int n = 0; n < MAX_CONTROLLERS; n++) {
		struct hda *h = next_controller(n);
		if (!h)
			break;
		if (probe(h, false) == 0) {
			syslog(LOG_INFO, "hda%d: no outputs: not a sound card", h->index);
			pci_release(&h->pci);   /* (its memory goes with the process) */
			continue;
		}
		int irq = sys_endpoint_create();
		if (irq >= 0 && pci_enable_msi(&h->pci, irq, 1) < 0) {
			sys_handle_close(irq);
			irq = -1;
		}
		snd_serve(h, irq);
	}
	return 0;               /* (nothing to drive) */
}

int main(int argc, char **argv)
{
	bool dump = false;
	int secs = 0;
	int ch;

	if (argc == 1)
		return serve();
	while ((ch = getopt(argc, argv, "dt:")) != -1) {
		switch (ch) {
		case 'd':
			dump = true;
			break;
		case 't':
			if ((secs = atoi(optarg)) <= 0)
				usage();
			break;
		default:
			usage();
		}
	}
	if (optind != argc)
		usage();
	openlog("hda", isatty(2) ? LOG_PERROR : 0, LOG_DAEMON);    /* (by hand: errors said) */

	int n = 0;
	bool ok = true;
	struct hda *h;
	while (n < MAX_CONTROLLERS && (h = next_controller(n))) {
		n++;
		probe(h, dump);
		if (secs)
			ok &= tone(h, secs);
	}
	if (n == 0) {
		fprintf(stderr, "hda: no HD Audio controller (another driver may have it)\n");
		return 1;
	}
	return ok ? 0 : 1;
}
