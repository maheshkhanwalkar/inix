/*
 * Streams: the controller's DMA engines.  A stream descriptor walks a
 * cyclic buffer in memory, described by a buffer descriptor list (BDL)
 * of its pieces, over and over while it runs, sending (an output
 * stream) its samples on the link under the stream's tag; the codec's
 * converters set to that tag play them.  Where it is in the buffer
 * (LPIB) says how far the hardware has got.
 *
 * The buffer is the caller's: physically contiguous (the tone of
 * "hda -t") or in pages anywhere (a PCM device's, a DMA memory object
 * programs map), described to the stream page by page.  A BDL entry
 * ending a period asks for an interrupt (IOC).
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
 * stream of tag 'tag', with room for a BDL of MAX_BDL entries.
 */
bool stream_init(struct hda *h, struct stream *s, unsigned index, unsigned tag)
{
	memset(s, 0, sizeof(*s));
	s->index = index;
	s->sd = SD_BASE + index * SD_SIZE;
	s->tag = tag;
	return (s->bdl = pci_dma_alloc(&h->pci, MAX_BDL * sizeof(struct bdl_entry),
				       &s->bdl_pa)) != NULL;
}

/*
 * Describe the buffer: size bytes, in periods of 'period' bytes (each
 * a multiple of 128, as the controller fetches), page i of it at
 * pages[i] (4096 bytes each).  False if that takes more than MAX_BDL
 * entries.
 */
bool stream_set_buffer(struct stream *s, const uint64_t *pages, size_t size, size_t period)
{
	unsigned n = 0;
	for (size_t at = 0; at < size;) {
		size_t end = (at / period + 1) * period;        /* this period's end */
		size_t page_end = (at / 4096 + 1) * 4096;
		size_t to = end < page_end ? end : page_end;
		if (to > size)
			to = size;
		if (n == MAX_BDL)
			return false;
		s->bdl[n++] = (struct bdl_entry){ .addr = pages[at / 4096] + at % 4096,
						  .len = to - at,
						  .flags = to == end || to == size ? BDL_IOC : 0 };
		at = to;
	}
	if (n < 2)
		return false;           /* (the controller wants two at least) */
	s->nbdl = n;
	s->size = size;
	return true;
}

/* Reset the descriptor: set SRST, see it set, clear it, see it clear. */
void stream_reset(struct hda *h, struct stream *s)
{
	sd_wr8(h, s, SD_CTL, sd_rd8(h, s, SD_CTL) & ~SDCTL_RUN);
	hda_wait8(h, s->sd + SD_CTL, SDCTL_RUN, 0, 10 * MS);
	sd_wr8(h, s, SD_CTL, SDCTL_SRST);
	hda_wait8(h, s->sd + SD_CTL, SDCTL_SRST, SDCTL_SRST, 10 * MS);
	sd_wr8(h, s, SD_CTL, 0);
	hda_wait8(h, s->sd + SD_CTL, SDCTL_SRST, 0, 10 * MS);
	sd_wr8(h, s, SD_STS, SDSTS_BCIS | SDSTS_FIFOE | SDSTS_DESE);    /* (cleared by ones) */
}

/* Run the stream from the buffer's start, in format fmt (FMT_*). */
void stream_start(struct hda *h, struct stream *s, uint16_t fmt)
{
	stream_reset(h, s);
	sd_wr32(h, s, SD_BDPL, s->bdl_pa);
	sd_wr32(h, s, SD_BDPU, s->bdl_pa >> 32);
	sd_wr32(h, s, SD_CBL, s->size);
	sd_wr16(h, s, SD_LVI, s->nbdl - 1);
	sd_wr16(h, s, SD_FMT, fmt);
	sd_wr8(h, s, SD_CTL_TAG, s->tag << 4);
	stream_run(h, s, true);
}

/* Stop or go on, where it is (a pause). */
void stream_run(struct hda *h, struct stream *s, bool run)
{
	if (run) {
		__atomic_thread_fence(__ATOMIC_SEQ_CST);        /* (the samples, before the engine) */
		sd_wr8(h, s, SD_CTL, SDCTL_RUN | SDCTL_IOCE);
	} else {
		sd_wr8(h, s, SD_CTL, 0);
		hda_wait8(h, s->sd + SD_CTL, SDCTL_RUN, 0, 10 * MS);
	}
}

void stream_stop(struct hda *h, struct stream *s)
{
	stream_run(h, s, false);
}

/* Where the hardware is in the buffer (bytes). */
uint32_t stream_position(struct hda *h, struct stream *s)
{
	return rd32(h, s->sd + SD_LPIB);
}

/* Its status bits (SDSTS_*), cleared. */
uint8_t stream_status(struct hda *h, struct stream *s)
{
	uint8_t st = sd_rd8(h, s, SD_STS);
	if (st)
		sd_wr8(h, s, SD_STS, st);
	return st;
}
