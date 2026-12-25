/*
 * Inflate: decode a deflate stream (RFC 1951).
 *
 * The bits come least significant first; Huffman codes are canonical,
 * given by their lengths, and decoded a bit at a time against the count
 * of codes of each length (as zlib's puff does: simple, and fast
 * enough).  Output goes through a 32 KiB window, which back references
 * copy from, and is written as the window fills.
 */
#include <string.h>
#include "deflate.h"

#define MAXBITS 15
#define WSIZE   32768

struct huffman {
	uint16_t count[MAXBITS + 1];    /* codes of each length */
	uint16_t symbol[320];           /* the symbols, in code order */
};

struct inflate {
	FILE *in, *out;
	uint32_t bitbuf;
	int bitcnt;
	uint8_t window[WSIZE];
	uint32_t wpos;                  /* next byte of the window */
	struct flate_sum *sum;
	const char *err;
	int eof;
};

static uint32_t crc_table[256];

uint32_t crc32_update(uint32_t crc, const void *buf, size_t n)
{
	if (!crc_table[1]) {
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t c = i;
			for (int k = 0; k < 8; k++)
				c = c & 1 ? 0xedb88320 ^ (c >> 1) : c >> 1;
			crc_table[i] = c;
		}
	}
	const uint8_t *p = buf;
	crc = ~crc;
	while (n--)
		crc = crc_table[(crc ^ *p++) & 0xff] ^ (crc >> 8);
	return ~crc;
}

static int bits(struct inflate *s, int need)
{
	while (s->bitcnt < need) {
		int c = getc(s->in);
		if (c == EOF) {
			s->eof = 1;
			c = 0;                  /* (reported once decoding stops) */
		}
		s->bitbuf |= (uint32_t)c << s->bitcnt;
		s->bitcnt += 8;
	}
	int v = s->bitbuf & ((1u << need) - 1);
	s->bitbuf >>= need;
	s->bitcnt -= need;
	return v;
}

static void flush_window(struct inflate *s, uint32_t n)
{
	if (n == 0)
		return;
	if (fwrite(s->window, 1, n, s->out) != n && !s->err)
		s->err = "write error";
	s->sum->crc = crc32_update(s->sum->crc, s->window, n);
	s->sum->size += n;
}

static void put(struct inflate *s, uint8_t c)
{
	s->window[s->wpos++] = c;
	if (s->wpos == WSIZE) {
		flush_window(s, WSIZE);
		s->wpos = 0;
	}
}

/* Build a code from its symbols' lengths; 0, or -1 if over-subscribed. */
static int build(struct huffman *h, const uint8_t *length, int n)
{
	uint16_t offs[MAXBITS + 1];
	memset(h->count, 0, sizeof(h->count));
	for (int i = 0; i < n; i++)
		h->count[length[i]]++;
	if (h->count[0] == n)
		return 0;               /* (no codes: an error only if one is used) */
	int left = 1;
	for (int len = 1; len <= MAXBITS; len++) {
		left = (left << 1) - h->count[len];
		if (left < 0)
			return -1;
	}
	offs[1] = 0;
	for (int len = 1; len < MAXBITS; len++)
		offs[len + 1] = offs[len] + h->count[len];
	for (int i = 0; i < n; i++)
		if (length[i])
			h->symbol[offs[length[i]]++] = i;
	return 0;
}

static int decode(struct inflate *s, const struct huffman *h)
{
	int code = 0, first = 0, index = 0;
	for (int len = 1; len <= MAXBITS; len++) {
		code |= bits(s, 1);
		int count = h->count[len];
		if (code - count < first)
			return h->symbol[index + (code - first)];
		index += count;
		first = (first + count) << 1;
		code <<= 1;
	}
	return -1;
}

static const uint16_t len_base[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
				      35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
static const uint8_t len_extra[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
				      3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const uint16_t dist_base[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129,
				       193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097,
				       6145, 8193, 12289, 16385, 24577 };
static const uint8_t dist_extra[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7,
				       8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };

static int codes(struct inflate *s, const struct huffman *lencode, const struct huffman *distcode)
{
	for (;;) {
		int sym = decode(s, lencode);
		if (s->eof) {
			s->err = "unexpected end of data";
			return -1;
		}
		if (sym < 0) {
			s->err = "bad code";
			return -1;
		}
		if (sym < 256) {
			put(s, sym);
			continue;
		}
		if (sym == 256)
			return 0;
		sym -= 257;
		if (sym >= 29) {
			s->err = "bad length";
			return -1;
		}
		int len = len_base[sym] + bits(s, len_extra[sym]);
		int dsym = decode(s, distcode);
		if (dsym < 0 || dsym >= 30) {
			s->err = "bad distance";
			return -1;
		}
		uint32_t dist = dist_base[dsym] + bits(s, dist_extra[dsym]);
		if (dist > s->sum->size + s->wpos) {
			s->err = "distance too far back";
			return -1;
		}
		uint32_t from = (s->wpos - dist) & (WSIZE - 1);
		while (len--) {
			put(s, s->window[from]);
			from = (from + 1) & (WSIZE - 1);
		}
	}
}

static int stored(struct inflate *s)
{
	s->bitbuf = 0;                  /* (to the byte) */
	s->bitcnt = 0;
	int a = getc(s->in), b = getc(s->in), c = getc(s->in), d = getc(s->in);
	if (d == EOF) {
		s->err = "unexpected end of data";
		return -1;
	}
	unsigned len = a | b << 8, nlen = c | d << 8;
	if (len != (~nlen & 0xffff)) {
		s->err = "bad stored block";
		return -1;
	}
	while (len--) {
		int ch = getc(s->in);
		if (ch == EOF) {
			s->err = "unexpected end of data";
			return -1;
		}
		put(s, ch);
	}
	return 0;
}

static int fixed(struct inflate *s)
{
	static struct huffman lencode, distcode;
	static int built;
	if (!built) {
		uint8_t lengths[288];
		int i = 0;
		for (; i < 144; i++) lengths[i] = 8;
		for (; i < 256; i++) lengths[i] = 9;
		for (; i < 280; i++) lengths[i] = 7;
		for (; i < 288; i++) lengths[i] = 8;
		build(&lencode, lengths, 288);
		for (i = 0; i < 30; i++)
			lengths[i] = 5;
		build(&distcode, lengths, 30);
		built = 1;
	}
	return codes(s, &lencode, &distcode);
}

static int dynamic(struct inflate *s)
{
	static const uint8_t order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2,
					   14, 1, 15 };
	uint8_t lengths[320];
	struct huffman lencode, distcode;
	int nlen = bits(s, 5) + 257, ndist = bits(s, 5) + 1, ncode = bits(s, 4) + 4;
	if (nlen > 286 || ndist > 30) {
		s->err = "bad counts";
		return -1;
	}
	memset(lengths, 0, 19);
	for (int i = 0; i < ncode; i++)
		lengths[order[i]] = bits(s, 3);
	if (build(&lencode, lengths, 19) < 0) {
		s->err = "bad code lengths";
		return -1;
	}
	for (int i = 0; i < nlen + ndist;) {
		int sym = decode(s, &lencode);
		if (sym < 0 || s->eof) {
			s->err = s->eof ? "unexpected end of data" : "bad code lengths";
			return -1;
		}
		if (sym < 16) {
			lengths[i++] = sym;
			continue;
		}
		int len = 0, rep;
		if (sym == 16) {
			if (i == 0) {
				s->err = "repeat with no first length";
				return -1;
			}
			len = lengths[i - 1];
			rep = 3 + bits(s, 2);
		} else if (sym == 17) {
			rep = 3 + bits(s, 3);
		} else {
			rep = 11 + bits(s, 7);
		}
		if (i + rep > nlen + ndist) {
			s->err = "too many lengths";
			return -1;
		}
		while (rep--)
			lengths[i++] = len;
	}
	if (lengths[256] == 0) {
		s->err = "no end-of-block code";
		return -1;
	}
	if (build(&lencode, lengths, nlen) < 0 || build(&distcode, lengths + nlen, ndist) < 0) {
		s->err = "bad code lengths";
		return -1;
	}
	return codes(s, &lencode, &distcode);
}

int inflate_stream(FILE *in, FILE *out, struct flate_sum *sum, const char **err)
{
	static struct inflate s;
	memset(&s, 0, sizeof(s));
	s.in = in;
	s.out = out;
	s.sum = sum;
	int last, r = 0;
	do {
		last = bits(&s, 1);
		int type = bits(&s, 2);
		if (s.eof) {
			s.err = "unexpected end of data";
			r = -1;
			break;
		}
		r = type == 0 ? stored(&s) : type == 1 ? fixed(&s) : type == 2 ? dynamic(&s) : -1;
		if (type == 3)
			s.err = "bad block type";
	} while (!last && r == 0);
	flush_window(&s, s.wpos);
	/* (bits reads a byte only when it needs one, so none is read past the end.) */
	*err = s.err;
	return r == 0 && !s.err ? 0 : -1;
}
