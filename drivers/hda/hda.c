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
 * So far this resets each controller, sets up the rings, and finds its
 * codecs and their widgets: "hda -d" prints them.  Streams (playing and
 * recording) are still to come.
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>
#include <inix/pci.h>
#include <inix/sys.h>
#include "hda.h"
#include "hdareg.h"

#define MS              1000000ull      /* (sys_clock and sys_sleep count nanoseconds) */
#define CMD_TIMEOUT     (100 * MS)
#define MAX_CONTROLLERS 4

static inline uint8_t rd8(struct hda *h, unsigned r) { return *(volatile uint8_t *)(h->regs + r); }
static inline uint16_t rd16(struct hda *h, unsigned r) { return *(volatile uint16_t *)(h->regs + r); }
static inline uint32_t rd32(struct hda *h, unsigned r) { return *(volatile uint32_t *)(h->regs + r); }
static inline void wr8(struct hda *h, unsigned r, uint8_t v) { *(volatile uint8_t *)(h->regs + r) = v; }
static inline void wr16(struct hda *h, unsigned r, uint16_t v) { *(volatile uint16_t *)(h->regs + r) = v; }
static inline void wr32(struct hda *h, unsigned r, uint32_t v) { *(volatile uint32_t *)(h->regs + r) = v; }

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
		while (h->rirb_rp != wp) {
			h->rirb_rp = (h->rirb_rp + 1) % h->rirb_n;
			__atomic_thread_fence(__ATOMIC_SEQ_CST);
			uint32_t r = h->rirb[h->rirb_rp].resp, ext = h->rirb[h->rirb_rp].ext;
			if (ext & RIRB_UNSOL)
				continue;       /* (not asked for yet) */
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
static bool intel_skl_plus(const struct pci_dev *d)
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
	if (!page)
		return false;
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
	wr16(h, RINTCNT, 1);
	wr8(h, RIRBCTL, RIRBCTL_DMA);
	return true;
}

static bool hda_init(struct hda *h)
{
	struct pci_dev *d = &h->pci;

	if (!(h->regs = pci_map_bar(d, 0, MAP_UNCACHED, NULL)))
		return false;
	pci_power_on(d);
	pci_write16(d, PCI_COMMAND, pci_read16(d, PCI_COMMAND) | PCI_CMD_MEMORY | PCI_CMD_MASTER);
	if (d->vendor == 0x8086)        /* traffic class 0 (TCSEL), as Intel's must be */
		pci_write32(d, PCI_TCSEL, pci_read32(d, PCI_TCSEL) & ~7u);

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
	return rings_init(h);
}

static void usage(void)
{
	fprintf(stderr, "usage: hda [-d]\n");
	exit(2);
}

int main(int argc, char **argv)
{
	bool dump = false;
	int ch;

	while ((ch = getopt(argc, argv, "d")) != -1) {
		switch (ch) {
		case 'd':
			dump = true;
			break;
		default:
			usage();
		}
	}
	openlog("hda", 0, LOG_DAEMON);

	struct pci_dev d = { 0 };
	int n = 0;
	while (n < MAX_CONTROLLERS && pci_find_class(4, 3, -1, &d)) {   /* multimedia: HD Audio */
		struct hda *h = calloc(1, sizeof(*h));
		if (!h)
			break;
		h->pci = d;
		h->index = n;
		if (!hda_init(h)) {
			pci_release(&h->pci);
			free(h);
			continue;
		}
		n++;
		uint16_t gcap = rd16(h, GCAP);
		if (dump)
			printf("hda%d: %04x:%04x at %02x:%02x.%x, %u output, %u input, %u bidirectional streams, codecs %#x\n",
			    h->index, d.vendor, d.device, d.bus, d.dev, d.fn, GCAP_OSS(gcap),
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
				syslog(LOG_INFO, "hda%d: codec %u: %s (%08x)", h->index, cad,
				    codec_name(c), c->vendor);
		}
	}
	if (n == 0) {
		fprintf(stderr, "hda: no HD Audio controller\n");
		return 1;
	}
	return 0;
}
