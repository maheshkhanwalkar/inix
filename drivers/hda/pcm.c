/*
 * The playback PCM device, /dev/snd/pcmC0D0p: one stream, played on
 * every output at once, as ALSA's PCM interface has it.
 *
 * Parameters.  A program narrows the hardware parameters with the
 * driver (HW_REFINE) until each is one value (HW_PARAMS): masks of the
 * accesses and formats, and intervals of the rest, which are tied to
 * each other (a period's bytes are its frames times the frame's bits
 * over 8, its time its frames over the rate, ...).  refine() applies
 * the hardware's limits and then those relations, again and again
 * until nothing changes, as Linux's rules do.
 *
 * The buffer is a DMA memory object, which a program may map (mmap
 * at offset 0: PipeWire does), or write to through WRITEI_FRAMES
 * (aplay).  The stream plays it round and round, an interrupt at the
 * end of each period; where it is, hw_ptr, and where the program has
 * written to, appl_ptr, count frames up to 'boundary' (a large multiple
 * of the buffer) and wrap there, as alsa-lib expects.  The program
 * learns and sets them through SYNC_PTR (no status and control pages
 * to map: alsa-lib falls back to it).  What has been played is
 * silenced at once, so that a stream left to run dry plays silence,
 * not the buffer again; running dry (an underrun) stops the stream
 * (XRUN), as on Linux.
 */
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <inix/fs.h>
#include <inix/ioctl.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include <sound/asound.h>
#include "hda.h"

#define MAX_BUFFER_BYTES (512 * 1024)   /* (BDL entries: one a page, and one a period, at most) */
#define MIN_PERIOD_BYTES 256
#define MAX_PERIODS      32
#define BYTES_ALIGN      128            /* the controller fetches 128 bytes at a time */

#define INFO (SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_MMAP_VALID | SNDRV_PCM_INFO_INTERLEAVED | \
	      SNDRV_PCM_INFO_BLOCK_TRANSFER | SNDRV_PCM_INFO_PAUSE)

static struct pcm {
	struct hda *h;
	struct stream s;
	int dma_res;                    /* the controller's, for DMA memory objects */
	bool busy;                      /* open (by one at a time) */
	snd_pcm_state_t state;

	/* What the hardware can do. */
	uint32_t formats;               /* SNDRV_PCM_FORMAT_* bits */
	unsigned msbits32;              /* significant bits of S32_LE's samples */
	uint16_t bits32;                /* their FMT_BITS_* */
	unsigned nrates;
	unsigned rates[12];             /* ascending */
	uint16_t rate_fmt[12];          /* their FMT_* */

	/* The parameters chosen (HW_PARAMS). */
	snd_pcm_format_t format;
	unsigned channels, rate, frame_bytes;
	snd_pcm_uframes_t period_size, buffer_size, boundary;
	uint16_t fmt;                   /* the stream's and the converters' FMT_* */
	int memobj;                     /* the buffer */
	uint8_t *buf;
	size_t map_size;                /* (its pages) */
	struct snd_pcm_sw_params sw;

	/* Where things are. */
	snd_pcm_uframes_t hw_ptr, appl_ptr, avail_max;
	snd_pcm_uframes_t last_pos;     /* in the buffer, at the last look */
	uint64_t last_ns;               /* ... which was then */
	struct timespec trigger_tstamp;

	/* Waiting. */
	struct {
		uint64_t token;         /* a write waiting for room (0: none) */
		struct snd_xferi x;
		void *data;
		size_t frames;
	} writer;
	uint64_t drainer;               /* a drain waiting for the end (0: none) */
	struct watchers watchers;
	uint64_t tick_ns;               /* how often to look while running (0: not running) */
} pcm;

/* ------------------------------------------------------ intervals */

typedef struct snd_interval iv;

static unsigned mul32(unsigned a, unsigned b)
{
	uint64_t n = (uint64_t)a * b;
	return n > UINT_MAX ? UINT_MAX : n;
}

static unsigned div32(unsigned a, unsigned b, unsigned *r)
{
	if (b == 0) {
		*r = 0;
		return UINT_MAX;
	}
	*r = a % b;
	return a / b;
}

static unsigned muldiv32(unsigned a, unsigned b, unsigned c, unsigned *r)
{
	uint64_t n = (uint64_t)a * b;
	if (c == 0) {
		*r = 0;
		return UINT_MAX;
	}
	*r = n % c;
	n /= c;
	if (n > UINT_MAX) {
		*r = 0;
		return UINT_MAX;
	}
	return n;
}

static bool iv_single(const iv *i)
{
	return !i->empty && (i->min == i->max ||
			     (i->min + 1 == i->max && (i->openmin || i->openmax)));
}

static unsigned iv_value(const iv *i)
{
	return i->openmin && !i->openmax ? i->max : i->min;
}

/* Narrow i to v: 1 if it changed, 0 if not, -EINVAL if nothing is left. */
static int iv_refine(iv *i, const iv *v)
{
	int changed = 0;

	if (i->empty || v->empty)
		return -EINVAL;
	if (i->min < v->min) {
		i->min = v->min;
		i->openmin = v->openmin;
		changed = 1;
	} else if (i->min == v->min && !i->openmin && v->openmin) {
		i->openmin = 1;
		changed = 1;
	}
	if (i->max > v->max) {
		i->max = v->max;
		i->openmax = v->openmax;
		changed = 1;
	} else if (i->max == v->max && !i->openmax && v->openmax) {
		i->openmax = 1;
		changed = 1;
	}
	if (!i->integer && v->integer) {
		i->integer = 1;
		changed = 1;
	}
	if (i->integer) {
		if (i->openmin) {
			i->min++;
			i->openmin = 0;
		}
		if (i->openmax) {
			i->max--;
			i->openmax = 0;
		}
	} else if (!i->openmin && !i->openmax && i->min == i->max) {
		i->integer = 1;
	}
	if (i->min > i->max || (i->min == i->max && (i->openmin || i->openmax))) {
		i->empty = 1;
		return -EINVAL;
	}
	return changed;
}

static int iv_minmax(iv *i, unsigned min, unsigned max, bool integer)
{
	iv v = { .min = min, .max = max, .integer = integer };
	return iv_refine(i, &v);
}

/* c = a * b */
static void iv_mul(const iv *a, const iv *b, iv *c)
{
	*c = (iv){ .min = mul32(a->min, b->min), .openmin = a->openmin || b->openmin,
		   .max = mul32(a->max, b->max), .openmax = a->openmax || b->openmax,
		   .integer = a->integer && b->integer, .empty = a->empty || b->empty };
}

/* c = a / b */
static void iv_div(const iv *a, const iv *b, iv *c)
{
	unsigned r;
	*c = (iv){ .empty = a->empty || b->empty };
	c->min = div32(a->min, b->max, &r);
	c->openmin = r || a->openmin || b->openmax;
	if (b->min > 0) {
		c->max = div32(a->max, b->min, &r);
		if (r) {
			c->max++;
			c->openmax = 1;
		} else {
			c->openmax = a->openmax || b->openmin;
		}
	} else {
		c->max = UINT_MAX;
	}
}

/* c = a * b / k */
static void iv_muldivk(const iv *a, const iv *b, unsigned k, iv *c)
{
	unsigned r;
	*c = (iv){ .empty = a->empty || b->empty };
	c->min = muldiv32(a->min, b->min, k, &r);
	c->openmin = r || a->openmin || b->openmin;
	c->max = muldiv32(a->max, b->max, k, &r);
	if (r) {
		c->max++;
		c->openmax = 1;
	} else {
		c->openmax = a->openmax || b->openmax;
	}
}

/* c = a * k / b */
static void iv_mulkdiv(const iv *a, unsigned k, const iv *b, iv *c)
{
	unsigned r;
	*c = (iv){ .empty = a->empty || b->empty };
	c->min = muldiv32(a->min, k, b->max, &r);
	c->openmin = r || a->openmin || b->openmax;
	if (b->min > 0) {
		c->max = muldiv32(a->max, k, b->min, &r);
		if (r) {
			c->max++;
			c->openmax = 1;
		} else {
			c->openmax = a->openmax || b->openmin;
		}
	} else {
		c->max = UINT_MAX;
	}
}

/* Multiples of 'step' only. */
static int iv_step(iv *i, unsigned step)
{
	unsigned min = i->min + (i->openmin ? 1 : 0), max = i->max - (i->openmax && i->max ? 1 : 0);
	min = (min + step - 1) / step * step;
	max = max / step * step;
	return iv_minmax(i, min, max, true);
}

/* ------------------------------------------------------ parameters */

#define MASK(p, k)  (&(p)->masks[(k) - SNDRV_PCM_HW_PARAM_FIRST_MASK])
#define IV(p, k)    (&(p)->intervals[(k) - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL])
#define NPARAMS     (SNDRV_PCM_HW_PARAM_LAST_INTERVAL + 1)

static unsigned format_width(snd_pcm_format_t f)
{
	return f == SNDRV_PCM_FORMAT_S16_LE ? 16 : f == SNDRV_PCM_FORMAT_S32_LE ? 32 : 0;
}

/* Narrow mask m to 'allowed' (bits 0-31): as iv_refine. */
static int mask_refine(struct snd_mask *m, uint32_t allowed)
{
	uint32_t old[8];
	memcpy(old, m->bits, sizeof(old));
	m->bits[0] &= allowed;
	memset(&m->bits[1], 0, sizeof(m->bits) - sizeof(m->bits[0]));
	if (m->bits[0] == 0)
		return -EINVAL;
	return memcmp(old, m->bits, sizeof(old)) != 0;
}

/* The supported rates within i, as an interval from the least to the greatest. */
static int rate_list(iv *i)
{
	unsigned lo = UINT_MAX, hi = 0;
	for (unsigned k = 0; k < pcm.nrates; k++) {
		unsigned r = pcm.rates[k];
		if (r < i->min || (r == i->min && i->openmin) || r > i->max ||
		    (r == i->max && i->openmax))
			continue;
		lo = r < lo ? r : lo;
		hi = r > hi ? r : hi;
	}
	if (lo > hi) {
		i->empty = 1;
		return -EINVAL;
	}
	return iv_minmax(i, lo, hi, true);
}

/* One pass of the hardware's limits and the parameters' relations: >0 if any changed. */
static int rules(struct snd_pcm_hw_params *p)
{
	iv t;
	int r, changed = 0;
#define APPLY(x) do { if ((r = (x)) < 0) return r; changed |= r; } while (0)

	/* The hardware's own. */
	APPLY(mask_refine(MASK(p, SNDRV_PCM_HW_PARAM_ACCESS),
			  1u << SNDRV_PCM_ACCESS_MMAP_INTERLEAVED |
			  1u << SNDRV_PCM_ACCESS_RW_INTERLEAVED));
	APPLY(mask_refine(MASK(p, SNDRV_PCM_HW_PARAM_FORMAT), pcm.formats));
	APPLY(mask_refine(MASK(p, SNDRV_PCM_HW_PARAM_SUBFORMAT), 1u << SNDRV_PCM_SUBFORMAT_STD));
	APPLY(iv_minmax(IV(p, SNDRV_PCM_HW_PARAM_CHANNELS), 2, 2, true));
	APPLY(rate_list(IV(p, SNDRV_PCM_HW_PARAM_RATE)));
	APPLY(iv_minmax(IV(p, SNDRV_PCM_HW_PARAM_PERIODS), 2, MAX_PERIODS, true));
	APPLY(iv_minmax(IV(p, SNDRV_PCM_HW_PARAM_PERIOD_BYTES), MIN_PERIOD_BYTES,
			MAX_BUFFER_BYTES / 2, true));
	APPLY(iv_step(IV(p, SNDRV_PCM_HW_PARAM_PERIOD_BYTES), BYTES_ALIGN));
	APPLY(iv_minmax(IV(p, SNDRV_PCM_HW_PARAM_BUFFER_BYTES), 2 * MIN_PERIOD_BYTES,
			MAX_BUFFER_BYTES, true));
	APPLY(iv_minmax(IV(p, SNDRV_PCM_HW_PARAM_SAMPLE_BITS), 0, UINT_MAX, true));
	APPLY(iv_minmax(IV(p, SNDRV_PCM_HW_PARAM_FRAME_BITS), 0, UINT_MAX, true));
	APPLY(iv_minmax(IV(p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE), 0, UINT_MAX, true));
	APPLY(iv_minmax(IV(p, SNDRV_PCM_HW_PARAM_BUFFER_SIZE), 0, UINT_MAX, true));

	/* Formats and sample bits. */
	unsigned wmin = UINT_MAX, wmax = 0;
	uint32_t keep = 0;
	iv *sb = IV(p, SNDRV_PCM_HW_PARAM_SAMPLE_BITS);
	for (snd_pcm_format_t f = 0; f < 32; f++) {
		unsigned w = format_width(f);
		if (!(MASK(p, SNDRV_PCM_HW_PARAM_FORMAT)->bits[0] & (1u << f)) || !w)
			continue;
		if (w < sb->min || w > sb->max)
			continue;
		keep |= 1u << f;
		wmin = w < wmin ? w : wmin;
		wmax = w > wmax ? w : wmax;
	}
	APPLY(mask_refine(MASK(p, SNDRV_PCM_HW_PARAM_FORMAT), keep));
	APPLY(iv_minmax(sb, wmin, wmax, true));

	/* Frames, bytes and time, each from the others. */
	iv *fb = IV(p, SNDRV_PCM_HW_PARAM_FRAME_BITS), *ch = IV(p, SNDRV_PCM_HW_PARAM_CHANNELS),
	   *rate = IV(p, SNDRV_PCM_HW_PARAM_RATE),
	   *ps = IV(p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE), *pb = IV(p, SNDRV_PCM_HW_PARAM_PERIOD_BYTES),
	   *pt = IV(p, SNDRV_PCM_HW_PARAM_PERIOD_TIME), *np = IV(p, SNDRV_PCM_HW_PARAM_PERIODS),
	   *bs = IV(p, SNDRV_PCM_HW_PARAM_BUFFER_SIZE), *bb = IV(p, SNDRV_PCM_HW_PARAM_BUFFER_BYTES),
	   *bt = IV(p, SNDRV_PCM_HW_PARAM_BUFFER_TIME);

	iv_mul(sb, ch, &t);             APPLY(iv_refine(fb, &t));
	iv_div(fb, ch, &t);             APPLY(iv_refine(sb, &t));
	iv_div(fb, sb, &t);             APPLY(iv_refine(ch, &t));
	iv_mulkdiv(pb, 8, ps, &t);      APPLY(iv_refine(fb, &t));
	iv_mulkdiv(bb, 8, bs, &t);      APPLY(iv_refine(fb, &t));
	iv_mulkdiv(ps, 1000000, pt, &t); APPLY(iv_refine(rate, &t));
	iv_mulkdiv(bs, 1000000, bt, &t); APPLY(iv_refine(rate, &t));
	iv_div(bs, ps, &t);             APPLY(iv_refine(np, &t));
	iv_div(bs, np, &t);             APPLY(iv_refine(ps, &t));
	iv_mulkdiv(pb, 8, fb, &t);      APPLY(iv_refine(ps, &t));
	iv_muldivk(pt, rate, 1000000, &t); APPLY(iv_refine(ps, &t));
	iv_mul(ps, np, &t);             APPLY(iv_refine(bs, &t));
	iv_mulkdiv(bb, 8, fb, &t);      APPLY(iv_refine(bs, &t));
	iv_muldivk(bt, rate, 1000000, &t); APPLY(iv_refine(bs, &t));
	iv_muldivk(ps, fb, 8, &t);      APPLY(iv_refine(pb, &t));
	iv_muldivk(bs, fb, 8, &t);      APPLY(iv_refine(bb, &t));
	iv_mulkdiv(ps, 1000000, rate, &t); APPLY(iv_refine(pt, &t));
	iv_mulkdiv(bs, 1000000, rate, &t); APPLY(iv_refine(bt, &t));
	return changed;
#undef APPLY
}

/*
 * HW_REFINE: narrow p as far as the hardware and the relations go;
 * 0, or -EINVAL if no configuration is left.  Its cmask says which
 * parameters changed; info, msbits and the rate are filled in.
 */
static int refine(struct snd_pcm_hw_params *p)
{
	struct snd_pcm_hw_params old = *p;
	int r;

	p->info = 0;
	p->fifo_size = 0;
	if (p->rmask & (1u << SNDRV_PCM_HW_PARAM_SAMPLE_BITS))
		p->msbits = 0;
	if (p->rmask & (1u << SNDRV_PCM_HW_PARAM_RATE))
		p->rate_num = p->rate_den = 0;
	for (int pass = 0; (r = rules(p)) > 0; pass++)
		if (pass == 100)
			break;          /* (it narrows by steps: stop somewhere) */
	if (r < 0)
		return r;

	for (int k = SNDRV_PCM_HW_PARAM_FIRST_MASK; k <= SNDRV_PCM_HW_PARAM_LAST_MASK; k++)
		if (memcmp(MASK(p, k), MASK(&old, k), sizeof(struct snd_mask)))
			p->cmask |= 1u << k;
	for (int k = SNDRV_PCM_HW_PARAM_FIRST_INTERVAL; k <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL; k++)
		if (memcmp(IV(p, k), IV(&old, k), sizeof(iv)))
			p->cmask |= 1u << k;
	p->rmask = 0;

	iv *sb = IV(p, SNDRV_PCM_HW_PARAM_SAMPLE_BITS);
	if (!p->msbits && iv_single(sb))
		p->msbits = iv_value(sb) == 32 ? pcm.msbits32 : iv_value(sb);
	iv *rate = IV(p, SNDRV_PCM_HW_PARAM_RATE);
	if (!p->rate_den && iv_single(rate)) {
		p->rate_num = iv_value(rate);
		p->rate_den = 1;
	}
	p->info = INFO;
	return 0;
}

/* Choose what is left open, as Linux does: the first or least of each, but the largest buffer. */
static int choose(struct snd_pcm_hw_params *p)
{
	static const int vars[] = {
		SNDRV_PCM_HW_PARAM_ACCESS, SNDRV_PCM_HW_PARAM_FORMAT, SNDRV_PCM_HW_PARAM_SUBFORMAT,
		SNDRV_PCM_HW_PARAM_CHANNELS, SNDRV_PCM_HW_PARAM_RATE, SNDRV_PCM_HW_PARAM_PERIOD_TIME,
		SNDRV_PCM_HW_PARAM_BUFFER_SIZE,
	};
	for (size_t v = 0; v < sizeof(vars) / sizeof(vars[0]); v++) {
		int k = vars[v], r;
		if (k <= SNDRV_PCM_HW_PARAM_LAST_MASK) {
			uint32_t b = MASK(p, k)->bits[0];
			if (b == 0)
				return -EINVAL;
			MASK(p, k)->bits[0] = b & -b;
		} else if (k == SNDRV_PCM_HW_PARAM_BUFFER_SIZE) {
			/*
			 * Its greatest; (an interval open there stays open: just
			 * under a value, as a time between two microseconds).
			 */
			iv *i = IV(p, k);
			i->min = i->max;
			i->openmin = i->openmax;
			if (i->openmin)
				i->min--;
		} else {
			iv *i = IV(p, k);
			i->max = i->min;
			i->openmax = i->openmin;
			if (i->openmax)
				i->max++;
		}
		p->rmask = ~0u;
		if ((r = refine(p)) < 0)
			return r;
	}
	return 0;
}

/* --------------------------------------------------------- the buffer */

static void free_buffer(void)
{
	if (pcm.buf)
		sys_vm_free(pcm.buf, pcm.map_size);
	if (pcm.memobj >= 0)
		sys_handle_close(pcm.memobj);
	pcm.buf = NULL;
	pcm.memobj = -1;
	pcm.map_size = 0;
}

/* The buffer for the parameters chosen, described to the stream. */
static int alloc_buffer(size_t bytes, size_t period_bytes)
{
	size_t size = (bytes + 4095) & ~(size_t)4095, npages = size / 4096;
	uint64_t pages[MAX_BUFFER_BYTES / 4096];
	long h = sys_memobj_create_dma(size, pcm.dma_res);

	if (h < 0)
		return h;
	pcm.memobj = h;
	pcm.map_size = size;
	long va = sys_vm_map_obj(h, 0, size, PROT_READ | PROT_WRITE);
	if (va < 0 || sys_memobj_pages(h, 0, pages, npages, pcm.dma_res) != (long)npages) {
		if (va >= 0)
			pcm.buf = (void *)va;
		free_buffer();
		return va < 0 ? va : -ENOMEM;
	}
	pcm.buf = (void *)va;
	memset(pcm.buf, 0, size);
	if (!stream_set_buffer(&pcm.s, pages, bytes, period_bytes)) {
		free_buffer();
		return -ENOMEM;
	}
	return 0;
}

static void outputs_attach(bool on)
{
	for (unsigned cad = 0; cad < MAX_CODECS; cad++) {
		struct codec *c = &pcm.h->codecs[cad];
		for (unsigned i = 0; c->afg && i < c->nout; i++) {
			if (on)
				codec_attach(pcm.h, c, &c->out[i], pcm.s.tag, pcm.fmt);
			else
				codec_detach(pcm.h, c, &c->out[i]);
		}
	}
}

/* ------------------------------------------------------- positions */

/* Room for the program to write (frames): may exceed the buffer, after an underrun. */
static long avail(void)
{
	long a = (long)pcm.hw_ptr + (long)pcm.buffer_size - (long)pcm.appl_ptr;
	if (a < 0)
		a += pcm.boundary;
	else if ((snd_pcm_uframes_t)a >= pcm.boundary)
		a -= pcm.boundary;
	return a;
}

/* Frames written and not yet played. */
static long hw_avail(void)
{
	return (long)pcm.buffer_size - avail();
}

static bool running(void)
{
	return pcm.state == SNDRV_PCM_STATE_RUNNING || pcm.state == SNDRV_PCM_STATE_DRAINING;
}

static void now(struct timespec *ts)
{
	clock_gettime(CLOCK_MONOTONIC, ts);
}

/* Zero n frames from frame position 'from': played, so silence if they play again. */
static void silence(snd_pcm_uframes_t from, snd_pcm_uframes_t n)
{
	if (n >= pcm.buffer_size) {
		memset(pcm.buf, 0, pcm.buffer_size * pcm.frame_bytes);
		return;
	}
	size_t at = from % pcm.buffer_size, first = n < pcm.buffer_size - at ? n : pcm.buffer_size - at;
	memset(pcm.buf + at * pcm.frame_bytes, 0, first * pcm.frame_bytes);
	memset(pcm.buf, 0, (n - first) * pcm.frame_bytes);
}

static void set_running(bool run)
{
	uint64_t period_ns = (uint64_t)pcm.period_size * 1000000000 / (pcm.rate ? pcm.rate : 1);
	__atomic_store_n(&pcm.tick_ns, run ? period_ns : 0, __ATOMIC_RELAXED);
	if (run)
		pcm.last_ns = sys_clock();
}

static void start(void)
{
	stream_start(pcm.h, &pcm.s, pcm.fmt);
	pcm.last_pos = 0;
	pcm.state = SNDRV_PCM_STATE_RUNNING;
	now(&pcm.trigger_tstamp);
	set_running(true);
}

/*
 * Go on after a pause.  The position seen across it is not to be
 * trusted (QEMU's controller starts the buffer again; Intel's go on), so
 * it is taken afresh: the pause played nothing.
 */
static void resume(void)
{
	stream_run(pcm.h, &pcm.s, true);
	pcm.last_pos = stream_position(pcm.h, &pcm.s) / pcm.frame_bytes % pcm.buffer_size;
	set_running(true);
}

static void stop(snd_pcm_state_t state)
{
	if (running() || pcm.state == SNDRV_PCM_STATE_PAUSED)
		stream_stop(pcm.h, &pcm.s);
	pcm.state = state;
	now(&pcm.trigger_tstamp);
	set_running(false);
}

static void wake(void);

/*
 * Where the hardware has got to: hw_ptr from the stream's position,
 * and whole buffers gone by unseen (counted by the time).  Then: an
 * underrun, the end of a drain.
 */
static void update(void)
{
	if (!running())
		return;
	uint64_t t = sys_clock();
	snd_pcm_uframes_t pos = stream_position(pcm.h, &pcm.s) / pcm.frame_bytes % pcm.buffer_size;
	snd_pcm_uframes_t d = (pos + pcm.buffer_size - pcm.last_pos) % pcm.buffer_size;
	uint64_t expected = (t - pcm.last_ns) * pcm.rate / 1000000000;
	while (d + pcm.buffer_size / 2 < expected)
		d += pcm.buffer_size;
	silence(pcm.hw_ptr, d);
	pcm.hw_ptr = (pcm.hw_ptr + d) % pcm.boundary;
	pcm.last_pos = pos;
	pcm.last_ns = t;

	long a = avail();
	if ((snd_pcm_uframes_t)a > pcm.avail_max)
		pcm.avail_max = a;
	if (pcm.state == SNDRV_PCM_STATE_DRAINING) {
		if (hw_avail() <= 0) {
			stop(SNDRV_PCM_STATE_SETUP);
			if (pcm.drainer)
				server_reply(pcm.drainer, 0, NULL, 0);
			pcm.drainer = 0;
		}
	} else if ((snd_pcm_uframes_t)a >= pcm.sw.stop_threshold) {
		stop(SNDRV_PCM_STATE_XRUN);
	}
}

/* Start, if prepared and as much is written as the program asked to start at. */
static void maybe_start(void)
{
	if (pcm.state == SNDRV_PCM_STATE_PREPARED && hw_avail() > 0 &&
	    (snd_pcm_uframes_t)hw_avail() >= pcm.sw.start_threshold)
		start();
}

/* Write n frames at appl_ptr. */
static void copy_in(const uint8_t *src, snd_pcm_uframes_t n)
{
	size_t at = pcm.appl_ptr % pcm.buffer_size;
	size_t first = n < pcm.buffer_size - at ? n : pcm.buffer_size - at;
	memcpy(pcm.buf + at * pcm.frame_bytes, src, first * pcm.frame_bytes);
	memcpy(pcm.buf, src + first * pcm.frame_bytes, (n - first) * pcm.frame_bytes);
	pcm.appl_ptr = (pcm.appl_ptr + n) % pcm.boundary;
}

/* The waiting write's answer (an error, or how many frames it put in), if it has one. */
static void writer_answer(long r)
{
	if (!pcm.writer.token)
		return;
	if (r >= 0)
		pcm.writer.x.result = r;
	server_reply(pcm.writer.token, r < 0 ? r : 0, r >= 0 ? &pcm.writer.x : NULL,
		     r >= 0 ? sizeof(pcm.writer.x) : 0);        /* (0, and the count in result) */
	free(pcm.writer.data);
	pcm.writer.token = 0;
	pcm.writer.data = NULL;
}

/* Room for the waiting write? */
static void serve_writer(void)
{
	if (!pcm.writer.token)
		return;
	if (!server_waiting(pcm.writer.token)) {
		free(pcm.writer.data);  /* (it gave up: done nothing) */
		pcm.writer.token = 0;
		pcm.writer.data = NULL;
		return;
	}
	if (pcm.state == SNDRV_PCM_STATE_XRUN) {
		writer_answer(-EPIPE);
		return;
	}
	if (pcm.state != SNDRV_PCM_STATE_PREPARED && pcm.state != SNDRV_PCM_STATE_RUNNING) {
		writer_answer(-EBADFD);
		return;
	}
	long a = avail();
	snd_pcm_uframes_t n = (snd_pcm_uframes_t)a < pcm.writer.frames ? (snd_pcm_uframes_t)a :
									pcm.writer.frames;
	if (a <= 0 || n == 0)
		return;
	copy_in(pcm.writer.data, n);
	maybe_start();
	writer_answer(n);
}

/* What a poller may do now. */
static unsigned ready(void)
{
	switch (pcm.state) {
	case SNDRV_PCM_STATE_PREPARED:
	case SNDRV_PCM_STATE_RUNNING:
	case SNDRV_PCM_STATE_PAUSED:
		return (snd_pcm_uframes_t)avail() >= pcm.sw.avail_min ? EPOLLOUT : 0;
	case SNDRV_PCM_STATE_DRAINING:
		return 0;
	default:
		return EPOLLOUT | EPOLLERR;
	}
}

static void wake(void)
{
	serve_writer();
	server_wake(&pcm.watchers, ready());
}

/* The stream's interrupt (or the ticker): see where it is. */
void pcm_interrupt(void)
{
	stream_status(pcm.h, &pcm.s);   /* (cleared; an error shows in the position) */
	if (!pcm.busy)
		return;
	update();
	wake();
}

uint64_t pcm_tick(void)
{
	return __atomic_load_n(&pcm.tick_ns, __ATOMIC_RELAXED);
}

/* --------------------------------------------------------- requests */

int pcm_info(struct snd_pcm_info *info)
{
	struct codec *c = NULL;
	for (unsigned cad = 0; cad < MAX_CODECS && !c; cad++)
		if (pcm.h->codecs[cad].afg && pcm.h->codecs[cad].nout)
			c = &pcm.h->codecs[cad];
	memset(info, 0, sizeof(*info));
	info->device = 0;
	info->subdevice = 0;
	info->stream = SNDRV_PCM_STREAM_PLAYBACK;
	info->card = 0;
	snprintf((char *)info->id, sizeof(info->id), "%s Analog", c ? codec_name(c) : "HDA");
	snprintf((char *)info->name, sizeof(info->name), "%s Analog", c ? codec_name(c) : "HDA");
	snprintf((char *)info->subname, sizeof(info->subname), "subdevice #0");
	info->dev_class = SNDRV_PCM_CLASS_GENERIC;
	info->dev_subclass = SNDRV_PCM_SUBCLASS_GENERIC_MIX;
	info->subdevices_count = 1;
	info->subdevices_avail = pcm.busy ? 0 : 1;
	return 0;
}

static long hw_params(struct snd_pcm_hw_params *p, struct ipc_msg *reply)
{
	if (running() || pcm.state == SNDRV_PCM_STATE_PAUSED)
		return -EBADFD;
	p->rmask = ~0u;
	long r = refine(p);
	if (r == 0)
		r = choose(p);
	if (r < 0)
		return r;

	snd_pcm_format_t format = __builtin_ctz(MASK(p, SNDRV_PCM_HW_PARAM_FORMAT)->bits[0]);
	unsigned channels = iv_value(IV(p, SNDRV_PCM_HW_PARAM_CHANNELS));
	unsigned rate = iv_value(IV(p, SNDRV_PCM_HW_PARAM_RATE));
	unsigned frame_bytes = format_width(format) / 8 * channels;
	snd_pcm_uframes_t period = iv_value(IV(p, SNDRV_PCM_HW_PARAM_PERIOD_SIZE));
	snd_pcm_uframes_t buffer = iv_value(IV(p, SNDRV_PCM_HW_PARAM_BUFFER_SIZE));
	if (!frame_bytes || !period || buffer < 2 * period || buffer % period ||
	    buffer * frame_bytes > MAX_BUFFER_BYTES)
		return -EINVAL;

	if (pcm.buf)
		outputs_attach(false);
	free_buffer();
	pcm.state = SNDRV_PCM_STATE_OPEN;
	if ((r = alloc_buffer(buffer * frame_bytes, period * frame_bytes)) < 0)
		return r;

	pcm.format = format;
	pcm.channels = channels;
	pcm.rate = rate;
	pcm.frame_bytes = frame_bytes;
	pcm.period_size = period;
	pcm.buffer_size = buffer;
	pcm.boundary = buffer;
	while (pcm.boundary * 2 <= LONG_MAX - buffer)
		pcm.boundary *= 2;
	uint16_t rfmt = 0;
	for (unsigned k = 0; k < pcm.nrates; k++)
		if (pcm.rates[k] == rate)
			rfmt = pcm.rate_fmt[k];
	pcm.fmt = rfmt | (format == SNDRV_PCM_FORMAT_S16_LE ? FMT_BITS_16 : pcm.bits32) |
		  FMT_CHANNELS(channels);
	pcm.sw = (struct snd_pcm_sw_params){
		.period_step = 1, .avail_min = period, .xfer_align = 1, .start_threshold = 1,
		.stop_threshold = buffer, .boundary = pcm.boundary,
	};
	pcm.hw_ptr = pcm.appl_ptr = pcm.avail_max = 0;
	outputs_attach(true);
	pcm.state = SNDRV_PCM_STATE_SETUP;
	reply->w[2] = frame_bytes;              /* (the file's unit: IOCD_UNIT) */
	return 0;
}

static long hw_free(void)
{
	if (running() || pcm.state == SNDRV_PCM_STATE_PAUSED)
		return -EBADFD;
	if (pcm.buf)
		outputs_attach(false);
	free_buffer();
	pcm.state = SNDRV_PCM_STATE_OPEN;
	return 0;
}

static long sw_params(struct snd_pcm_sw_params *sw)
{
	if (pcm.state == SNDRV_PCM_STATE_OPEN)
		return -EBADFD;
	if (sw->tstamp_mode > SNDRV_PCM_TSTAMP_LAST || sw->avail_min == 0 ||
	    sw->tstamp_type > SNDRV_PCM_TSTAMP_TYPE_LAST)
		return -EINVAL;
	if (sw->silence_size >= pcm.boundary) {
		if (sw->silence_threshold != 0)
			return -EINVAL;
	} else if (sw->silence_size > sw->silence_threshold ||
		   sw->silence_threshold > pcm.buffer_size) {
		return -EINVAL;
	}
	sw->boundary = pcm.boundary;
	pcm.sw = *sw;
	update();
	wake();
	return 0;
}

static void status(struct snd_pcm_status *st)
{
	update();
	struct timespec ts;
	now(&ts);
	memset(st, 0, sizeof(*st));
	st->state = pcm.state;
	st->trigger_tstamp = pcm.trigger_tstamp;
	st->tstamp = ts;
	st->appl_ptr = pcm.appl_ptr;
	st->hw_ptr = pcm.hw_ptr;
	if (running() || pcm.state == SNDRV_PCM_STATE_PAUSED)
		st->delay = hw_avail();
	st->avail = pcm.state == SNDRV_PCM_STATE_OPEN ? 0 : avail();
	st->avail_max = pcm.avail_max > (snd_pcm_uframes_t)st->avail ? pcm.avail_max : st->avail;
	pcm.avail_max = 0;
	st->suspended_state = SNDRV_PCM_STATE_OPEN;
	st->audio_tstamp = ts;
	st->driver_tstamp = ts;
}

/* For DELAY and HWSYNC: is the stream somewhere it has a position? */
static long positioned(void)
{
	switch (pcm.state) {
	case SNDRV_PCM_STATE_XRUN:
		return -EPIPE;
	case SNDRV_PCM_STATE_RUNNING:
	case SNDRV_PCM_STATE_DRAINING:
	case SNDRV_PCM_STATE_PREPARED:
	case SNDRV_PCM_STATE_PAUSED:
		update();
		return 0;
	default:
		return -EBADFD;
	}
}

static long sync_ptr(struct snd_pcm_sync_ptr *sp)
{
	/*
	 * In any state, as Linux's (alsa-lib asks at once, opening), but
	 * the hardware's position only with one (EBADFD), and not after an
	 * underrun (EPIPE).  Before the parameters, there is no position
	 * to give.
	 */
	long r;
	if ((sp->flags & SNDRV_PCM_SYNC_PTR_HWSYNC) && (r = positioned()) < 0)
		return r;
	if (!(sp->flags & SNDRV_PCM_SYNC_PTR_APPL) && pcm.state != SNDRV_PCM_STATE_OPEN) {
		if (sp->c.control.appl_ptr >= pcm.boundary)
			return -EINVAL;
		pcm.appl_ptr = sp->c.control.appl_ptr;
	}
	if (!(sp->flags & SNDRV_PCM_SYNC_PTR_AVAIL_MIN))
		pcm.sw.avail_min = sp->c.control.avail_min ? sp->c.control.avail_min : 1;
	struct timespec ts;
	now(&ts);
	memset(&sp->s, 0, sizeof(sp->s));
	sp->s.status.state = pcm.state;
	sp->s.status.hw_ptr = pcm.hw_ptr;
	sp->s.status.tstamp = ts;
	sp->s.status.suspended_state = SNDRV_PCM_STATE_OPEN;
	sp->s.status.audio_tstamp = ts;
	memset(&sp->c, 0, sizeof(sp->c));
	sp->c.control.appl_ptr = pcm.appl_ptr;
	sp->c.control.avail_min = pcm.sw.avail_min;
	wake();
	return 0;
}

static long prepare(void)
{
	if (pcm.state == SNDRV_PCM_STATE_OPEN || pcm.state == SNDRV_PCM_STATE_DISCONNECTED)
		return -EBADFD;
	if (running())
		return -EBUSY;
	if (pcm.state == SNDRV_PCM_STATE_PAUSED)
		stop(SNDRV_PCM_STATE_SETUP);
	stream_reset(pcm.h, &pcm.s);
	memset(pcm.buf, 0, pcm.buffer_size * pcm.frame_bytes);
	pcm.hw_ptr = pcm.appl_ptr = pcm.avail_max = 0;
	pcm.state = SNDRV_PCM_STATE_PREPARED;
	wake();
	return 0;
}

static long drop(void)
{
	if (pcm.state == SNDRV_PCM_STATE_OPEN || pcm.state == SNDRV_PCM_STATE_DISCONNECTED)
		return -EBADFD;
	if (pcm.state != SNDRV_PCM_STATE_SETUP)
		stop(SNDRV_PCM_STATE_SETUP);
	if (pcm.drainer)
		server_reply(pcm.drainer, 0, NULL, 0);
	pcm.drainer = 0;
	wake();                         /* (a waiting writer: EBADFD) */
	return 0;
}

static long drain(struct ipc_msg *req)
{
	switch (pcm.state) {
	case SNDRV_PCM_STATE_OPEN:
	case SNDRV_PCM_STATE_DISCONNECTED:
		return -EBADFD;
	case SNDRV_PCM_STATE_SETUP:
		return 0;
	case SNDRV_PCM_STATE_XRUN:
		stop(SNDRV_PCM_STATE_SETUP);
		wake();
		return 0;
	case SNDRV_PCM_STATE_PREPARED:
		if (hw_avail() <= 0) {
			pcm.state = SNDRV_PCM_STATE_SETUP;
			wake();
			return 0;
		}
		start();
		break;
	case SNDRV_PCM_STATE_PAUSED:
		resume();
		break;
	default:
		break;
	}
	pcm.state = SNDRV_PCM_STATE_DRAINING;
	update();
	if (pcm.state != SNDRV_PCM_STATE_DRAINING)
		return 0;               /* (played already) */
	wake();
	if (req->w[2] & IO_NOWAIT)
		return -EAGAIN;
	if (pcm.drainer)
		return -EBUSY;
	pcm.drainer = req->token;
	return SERVER_DEFER;
}

static long pause_(int push)
{
	if (push) {
		if (pcm.state != SNDRV_PCM_STATE_RUNNING)
			return -EBADFD;
		update();
		if (pcm.state != SNDRV_PCM_STATE_RUNNING)
			return -EPIPE;
		stream_run(pcm.h, &pcm.s, false);
		pcm.state = SNDRV_PCM_STATE_PAUSED;
		set_running(false);
	} else {
		if (pcm.state != SNDRV_PCM_STATE_PAUSED)
			return -EBADFD;
		resume();
		pcm.state = SNDRV_PCM_STATE_RUNNING;
	}
	now(&pcm.trigger_tstamp);
	wake();
	return 0;
}

/* REWIND (back over frames not yet played) and FORWARD: how many it moved. */
static long move(snd_pcm_uframes_t *frames, bool back)
{
	long r = positioned();
	if (r < 0)
		return r;
	long room = back ? hw_avail() : avail();
	snd_pcm_uframes_t n = room <= 0 ? 0 : (snd_pcm_uframes_t)room;
	if (n > *frames)
		n = *frames;
	pcm.appl_ptr = back ? (pcm.appl_ptr + pcm.boundary - n) % pcm.boundary :
			      (pcm.appl_ptr + n) % pcm.boundary;
	*frames = n;
	wake();
	return 0;
}

static long writei(struct ioc_req *io, struct ipc_msg *req)
{
	struct snd_xferi *x = (void *)io->arg;
	snd_pcm_uframes_t frames = io->len[0];

	if (pcm.state == SNDRV_PCM_STATE_XRUN)
		return -EPIPE;
	if (pcm.state != SNDRV_PCM_STATE_PREPARED && pcm.state != SNDRV_PCM_STATE_RUNNING)
		return -EBADFD;
	if (pcm.writer.token)
		return -EBUSY;
	update();
	if (pcm.state == SNDRV_PCM_STATE_XRUN)
		return -EPIPE;
	long a = avail();
	snd_pcm_uframes_t n = a <= 0 ? 0 : (snd_pcm_uframes_t)a < frames ? (snd_pcm_uframes_t)a : frames;
	if (n == 0 && frames > 0) {
		if (req->w[2] & IO_NOWAIT)
			return -EAGAIN;
		/* Wait for room, keeping the frames (the request's data goes with it). */
		if (!(pcm.writer.data = malloc(frames * pcm.frame_bytes)))
			return -ENOMEM;
		memcpy(pcm.writer.data, io->in[0], frames * pcm.frame_bytes);
		pcm.writer.frames = frames;
		pcm.writer.x = *x;
		pcm.writer.token = req->token;
		return SERVER_DEFER;
	}
	copy_in(io->in[0], n);
	maybe_start();
	x->result = n;
	wake();
	return 0;                       /* (as Linux: how many, in result) */
}

static long do_ioctl(struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	static struct ioc_req io;
	static char out[IPC_MAX_BULK];
	long r = ioc_unpack(&io, req, buf, pcm.state == SNDRV_PCM_STATE_OPEN ? 0 : pcm.frame_bytes,
			    out, sizeof(out));
	int *ip = (int *)io.arg;

	if (r < 0)
		return r;
	switch (io.request) {
	case SNDRV_PCM_IOCTL_PVERSION:
		*ip = SNDRV_PCM_VERSION;
		break;
	case SNDRV_PCM_IOCTL_INFO:
		r = pcm_info((void *)io.arg);
		break;
	case SNDRV_PCM_IOCTL_TSTAMP:
		r = *ip >= 0 && *ip <= SNDRV_PCM_TSTAMP_LAST ? 0 : -EINVAL;
		if (r == 0)
			pcm.sw.tstamp_mode = *ip;
		break;
	case SNDRV_PCM_IOCTL_TTSTAMP:
		r = *ip >= 0 && *ip <= SNDRV_PCM_TSTAMP_TYPE_LAST ? 0 : -EINVAL;
		if (r == 0)
			pcm.sw.tstamp_type = *ip;
		break;
	case SNDRV_PCM_IOCTL_USER_PVERSION:
		break;
	case SNDRV_PCM_IOCTL_HW_REFINE:
		r = refine((void *)io.arg);
		break;
	case SNDRV_PCM_IOCTL_HW_PARAMS:
		r = hw_params((void *)io.arg, reply);
		break;
	case SNDRV_PCM_IOCTL_HW_FREE:
		r = hw_free();
		break;
	case SNDRV_PCM_IOCTL_SW_PARAMS:
		r = sw_params((void *)io.arg);
		break;
	case SNDRV_PCM_IOCTL_STATUS:
	case SNDRV_PCM_IOCTL_STATUS_EXT:
		status((void *)io.arg);
		break;
	case SNDRV_PCM_IOCTL_DELAY:
		if ((r = positioned()) == 0)
			*(snd_pcm_sframes_t *)io.arg = hw_avail();
		break;
	case SNDRV_PCM_IOCTL_HWSYNC:
		r = positioned();
		break;
	case SNDRV_PCM_IOCTL_SYNC_PTR:
		r = sync_ptr((void *)io.arg);
		break;
	case SNDRV_PCM_IOCTL_CHANNEL_INFO: {
		struct snd_pcm_channel_info *ci = (void *)io.arg;
		if (pcm.state == SNDRV_PCM_STATE_OPEN)
			r = -EBADFD;
		else if (ci->channel >= pcm.channels)
			r = -EINVAL;
		else {
			ci->offset = 0;
			ci->first = ci->channel * pcm.frame_bytes * 8 / pcm.channels;
			ci->step = pcm.frame_bytes * 8;
		}
		break;
	}
	case SNDRV_PCM_IOCTL_PREPARE:
		r = prepare();
		break;
	case SNDRV_PCM_IOCTL_RESET:
		if ((r = positioned()) == 0) {
			pcm.appl_ptr = pcm.hw_ptr;
			wake();
		}
		break;
	case SNDRV_PCM_IOCTL_START:
		if (pcm.state != SNDRV_PCM_STATE_PREPARED)
			r = -EBADFD;
		else if (hw_avail() <= 0)
			r = -EPIPE;
		else {
			start();
			wake();
		}
		break;
	case SNDRV_PCM_IOCTL_DROP:
		r = drop();
		break;
	case SNDRV_PCM_IOCTL_DRAIN:
		r = drain(req);
		break;
	case _IO('A', _IOC_NR(SNDRV_PCM_IOCTL_PAUSE)):
		r = pause_((int)req->w[1]);
		break;
	case SNDRV_PCM_IOCTL_REWIND:
	case SNDRV_PCM_IOCTL_FORWARD:
		r = move((snd_pcm_uframes_t *)io.arg, io.request == SNDRV_PCM_IOCTL_REWIND);
		break;
	case SNDRV_PCM_IOCTL_XRUN:
		if (pcm.state == SNDRV_PCM_STATE_XRUN)
			break;
		if (pcm.state != SNDRV_PCM_STATE_RUNNING && pcm.state != SNDRV_PCM_STATE_PREPARED &&
		    pcm.state != SNDRV_PCM_STATE_PAUSED && pcm.state != SNDRV_PCM_STATE_DRAINING)
			r = -EBADFD;
		else {
			stop(SNDRV_PCM_STATE_XRUN);
			wake();
		}
		break;
	case SNDRV_PCM_IOCTL_WRITEI_FRAMES:
		r = writei(&io, req);
		break;
	case SNDRV_PCM_IOCTL_READI_FRAMES:
	case SNDRV_PCM_IOCTL_WRITEN_FRAMES:
	case SNDRV_PCM_IOCTL_READN_FRAMES:
		r = -EINVAL;            /* (playback, interleaved: WRITEI only) */
		break;
	case SNDRV_PCM_IOCTL_UNLINK:
		r = -EALREADY;          /* (never linked) */
		break;
	default:
		return -ENOTTY;
	}
	if (r >= 0 && r != SERVER_DEFER) {
		reply->sbuf = out;
		reply->slen = ioc_pack(&io);
	}
	return r;
}

/* mmap of the buffer (offset 0); not of status and control pages (SYNC_PTR instead). */
static long do_map(struct ipc_msg *req, struct ipc_msg *reply)
{
	uint64_t off = req->w[0], len = req->w[1];
	if (off != SNDRV_PCM_MMAP_OFFSET_DATA)
		return -ENXIO;
	if (pcm.state == SNDRV_PCM_STATE_OPEN || pcm.memobj < 0)
		return -EBADFD;
	if (len > pcm.map_size)
		return -EINVAL;
	int h = sys_handle_dup(pcm.memobj, req->w[2] & PROT_WRITE ? 0 : MEMOBJ_RDONLY);
	if (h < 0)
		return h;
	reply->tag = IPC_TAG_HANDLE;
	reply->w[1] = 0;
	reply->w[3] = h;
	return 0;
}

long pcm_request(void *file, struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	(void)file;
	switch (IPC_LABEL(req->tag)) {
	case FILE_IOCTL:
		return do_ioctl(req, buf, reply);
	case FILE_MAP:
		return do_map(req, reply);
	case FILE_POLL:
		update();
		return server_poll(&pcm.watchers, req, ready());
	case FILE_READ:
	case FILE_WRITE:
		return -EINVAL;
	default:
		return FS_UNHANDLED;
	}
}

int pcm_open(void **file)
{
	if (pcm.busy)
		return -EBUSY;
	pcm.busy = true;
	pcm.state = SNDRV_PCM_STATE_OPEN;
	*file = &pcm;
	return 0;
}

void pcm_release(void *file)
{
	(void)file;
	if (running() || pcm.state == SNDRV_PCM_STATE_PAUSED)
		stop(SNDRV_PCM_STATE_SETUP);
	if (pcm.drainer)
		server_reply(pcm.drainer, -EBADFD, NULL, 0);
	pcm.drainer = 0;
	writer_answer(-EBADFD);
	server_wake(&pcm.watchers, EPOLLOUT | EPOLLERR);
	if (pcm.buf)
		outputs_attach(false);
	free_buffer();
	pcm.state = SNDRV_PCM_STATE_OPEN;
	pcm.busy = false;
}

/* ---------------------------------------------------------- setup */

/*
 * What every output's DAC can do: S16_LE, and S32_LE if they take
 * 20, 24 or 32 bits (in 32-bit containers); the rates the controller's
 * formats can say (48 or 44.1 kHz, times or over small numbers).
 */
bool pcm_init(struct hda *h, unsigned index)
{
	static const struct { unsigned rate; uint16_t fmt; } rates[] = {   /* P_PCM's bits 0-10 */
		{ 8000, FMT_DIV(6) }, { 11025, FMT_44K | FMT_DIV(4) }, { 16000, FMT_DIV(3) },
		{ 22050, FMT_44K | FMT_DIV(2) }, { 32000, FMT_MULT(2) | FMT_DIV(3) },
		{ 44100, FMT_44K }, { 48000, 0 }, { 88200, FMT_44K | FMT_MULT(2) },
		{ 96000, FMT_MULT(2) }, { 176400, FMT_44K | FMT_MULT(4) },
		{ 192000, FMT_MULT(4) },
	};
	uint32_t caps = ~0u;

	pcm.h = h;
	pcm.memobj = -1;
	pcm.state = SNDRV_PCM_STATE_OPEN;
	if (!stream_init(h, &pcm.s, index, 1) || (pcm.dma_res = pci_dma_resource(&h->pci)) < 0)
		return false;
	for (unsigned cad = 0; cad < MAX_CODECS; cad++) {
		struct codec *c = &h->codecs[cad];
		for (unsigned i = 0; c->afg && i < c->nout; i++)
			caps &= codec_dac_pcm(c, &c->out[i]);
	}
	if (caps & (1u << 17))
		pcm.formats |= 1u << SNDRV_PCM_FORMAT_S16_LE;
	if (caps & (1u << 20)) {
		pcm.bits32 = FMT_BITS_32;
		pcm.msbits32 = 32;
	} else if (caps & (1u << 19)) {
		pcm.bits32 = FMT_BITS_24;
		pcm.msbits32 = 24;
	} else if (caps & (1u << 18)) {
		pcm.bits32 = FMT_BITS_20;
		pcm.msbits32 = 20;
	}
	if (pcm.bits32)
		pcm.formats |= 1u << SNDRV_PCM_FORMAT_S32_LE;
	for (unsigned k = 0; k < sizeof(rates) / sizeof(rates[0]); k++)
		if (caps & (1u << k)) {
			pcm.rates[pcm.nrates] = rates[k].rate;
			pcm.rate_fmt[pcm.nrates++] = rates[k].fmt;
		}
	if (!pcm.formats || !pcm.nrates) {
		/* (A DAC that says nothing: the base format, which every one must take.) */
		pcm.formats = 1u << SNDRV_PCM_FORMAT_S16_LE;
		pcm.rates[0] = 48000;
		pcm.rate_fmt[0] = 0;
		pcm.nrates = 1;
	}
	return true;
}
