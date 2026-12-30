/*
 * Streams: the controller's DMA engines.  A stream descriptor walks a
 * cyclic buffer in memory, described by a buffer descriptor list (BDL)
 * of its pieces, over and over while it runs, sending (an output
 * stream) its samples on the link under the stream's tag; the codec's
 * converters set to that tag play them.  Where it is in the buffer
 * (LPIB) says how far the hardware has got.
 */
#include <string.h>
#include <inix/sys.h>
#include "hda.h"

static void sd_wr8(struct hda *h, struct stream *s, unsigned r, uint8_t v) { wr8(h, s->sd + r, v); }
static void sd_wr16(struct hda *h, struct stream *s, unsigned r, uint16_t v) { wr16(h, s->sd + r, v); }
static void sd_wr32(struct hda *h, struct stream *s, unsigned r, uint32_t v) { wr32(h, s->sd + r, v); }
static uint8_t sd_rd8(struct hda *h, struct stream *s, unsigned r) { return rd8(h, s->sd + r); }

/*
 * Descriptor 'index' (inputs first, then outputs: GCAP's counts) as a
 * stream of tag 'tag', with a cyclic buffer of size bytes in nfrags
 * equal pieces (size a multiple of 128 * nfrags; 2 to 256 pieces).
 */
bool stream_init(struct hda *h, struct stream *s, unsigned index, unsigned tag,
		 size_t size, unsigned nfrags)
{
	memset(s, 0, sizeof(*s));
	s->sd = SD_BASE + index * SD_SIZE;
	s->tag = tag;
	s->size = size;
	s->nfrags = nfrags;
	if (nfrags < 2 || nfrags > 256 || size % (128 * nfrags))
		return false;
	if (!(s->bdl = pci_dma_alloc(&h->pci, nfrags * sizeof(struct bdl_entry), &s->bdl_pa)) ||
	    !(s->buf = pci_dma_alloc(&h->pci, size, &s->buf_pa)))
		return false;
	for (unsigned i = 0; i < nfrags; i++)
		s->bdl[i] = (struct bdl_entry){ .addr = s->buf_pa + i * (size / nfrags),
						.len = size / nfrags, .flags = BDL_IOC };
	return true;
}

/* Reset the descriptor: set SRST, see it set, clear it, see it clear. */
static void stream_reset(struct hda *h, struct stream *s)
{
	sd_wr8(h, s, SD_CTL, sd_rd8(h, s, SD_CTL) & ~SDCTL_RUN);
	hda_wait8(h, s->sd + SD_CTL, SDCTL_RUN, 0, 10 * MS);
	sd_wr8(h, s, SD_CTL, SDCTL_SRST);
	hda_wait8(h, s->sd + SD_CTL, SDCTL_SRST, SDCTL_SRST, 10 * MS);
	sd_wr8(h, s, SD_CTL, 0);
	hda_wait8(h, s->sd + SD_CTL, SDCTL_SRST, 0, 10 * MS);
}

/* Run the stream from the buffer's start, in format fmt (FMT_*). */
void stream_start(struct hda *h, struct stream *s, uint16_t fmt)
{
	stream_reset(h, s);
	sd_wr8(h, s, SD_STS, SDSTS_BCIS | SDSTS_FIFOE | SDSTS_DESE);    /* (cleared by ones) */
	sd_wr32(h, s, SD_BDPL, s->bdl_pa);
	sd_wr32(h, s, SD_BDPU, s->bdl_pa >> 32);
	sd_wr32(h, s, SD_CBL, s->size);
	sd_wr16(h, s, SD_LVI, s->nfrags - 1);
	sd_wr16(h, s, SD_FMT, fmt);
	sd_wr8(h, s, SD_CTL_TAG, s->tag << 4);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);        /* (the samples, before the engine) */
	sd_wr8(h, s, SD_CTL, SDCTL_RUN);
}

void stream_stop(struct hda *h, struct stream *s)
{
	sd_wr8(h, s, SD_CTL, 0);
	hda_wait8(h, s->sd + SD_CTL, SDCTL_RUN, 0, 10 * MS);
}

/* Where the hardware is in the buffer (bytes). */
uint32_t stream_position(struct hda *h, struct stream *s)
{
	return rd32(h, s->sd + SD_LPIB);
}
