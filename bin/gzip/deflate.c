/*
 * Deflate: compress to a deflate stream (RFC 1951).
 *
 * Matches are found with hash chains over a 32 KiB window: the head of
 * each chain is the latest position whose next three bytes hash there,
 * and prev links each position to the one before with the same hash.
 * The level sets how far down a chain to look, and from level 4 a match
 * is put off by a byte if the next one is longer (lazy matching).
 *
 * Symbols are gathered into blocks of up to BLOCK_SYMS; each block is
 * written with its own Huffman codes, the fixed ones or stored, as is
 * smallest.  Codes are made by Huffman's method and, past 15 bits (7
 * for the code-length code), limited as miniz does: lengths are shifted
 * until the Kraft sum is whole again, and given out by frequency.
 */
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include "deflate.h"

#define WSIZE      32768
#define WMASK      (WSIZE - 1)
#define BUFSIZE    (8 * WSIZE)        /* the window, and what is read ahead */
#define MIN_MATCH  3
#define MAX_MATCH  258
#define HBITS      15
#define HSIZE      (1 << HBITS)
#define BLOCK_SYMS 16384

struct deflate {
	FILE *in, *out;
	struct flate_sum *sum;
	uint8_t buf[BUFSIZE + MAX_MATCH];
	uint32_t start, end;            /* buf[start..end): read, not yet coded */
	uint64_t base;                  /* the stream position of buf[0] */
	bool in_eof;
	uint64_t head[HSIZE], prev[WSIZE];  /* stream positions + 1; 0: none */
	int max_chain, good_lazy;

	/* The block being gathered: literals (dist 0) and matches. */
	uint16_t sym_len[BLOCK_SYMS];   /* literal byte, or match length */
	uint16_t sym_dist[BLOCK_SYMS];
	int nsyms;
	uint32_t block_start;           /* where its bytes begin in buf */
	uint32_t lit_freq[286], dist_freq[30];

	uint64_t bitbuf;
	int bitcnt;
	bool error;
};

/* ------------------------------------------------------------ bits out */

static void put_bits(struct deflate *s, uint32_t v, int n)
{
	s->bitbuf |= (uint64_t)v << s->bitcnt;
	s->bitcnt += n;
	while (s->bitcnt >= 8) {
		if (putc(s->bitbuf & 0xff, s->out) == EOF)
			s->error = true;
		s->bitbuf >>= 8;
		s->bitcnt -= 8;
	}
}

static void align_byte(struct deflate *s)
{
	if (s->bitcnt)
		put_bits(s, 0, 8 - s->bitcnt);
}

/* ------------------------------------------------------------ Huffman codes */

struct code {
	uint8_t len[288];
	uint16_t bits[288];             /* reversed, ready to send */
};

static uint16_t reverse(uint16_t v, int n)
{
	uint16_t r = 0;
	while (n--) {
		r = r << 1 | (v & 1);
		v >>= 1;
	}
	return r;
}

/* Canonical codes from lengths (RFC 1951 3.2.2). */
static void assign_codes(struct code *c, int n)
{
	uint16_t count[16] = { 0 }, next[16];
	for (int i = 0; i < n; i++)
		count[c->len[i]]++;
	count[0] = 0;
	uint16_t code = 0;
	for (int b = 1; b < 16; b++) {
		code = (code + count[b - 1]) << 1;
		next[b] = code;
	}
	for (int i = 0; i < n; i++)
		if (c->len[i])
			c->bits[i] = reverse(next[c->len[i]]++, c->len[i]);
}

/* Lengths for n symbols of the given frequencies, none over max_len. */
static void make_lengths(struct code *c, const uint32_t *freq, int n, int max_len)
{
	/* Huffman's method on a node array: leaves 0..m-1, then the joins. */
	int sym[288], m = 0;
	uint32_t weight[576];
	int parent[576];
	bool done[576];
	memset(c->len, 0, n);
	for (int i = 0; i < n; i++)
		if (freq[i])
			sym[m++] = i;
	if (m == 0)
		return;
	if (m == 1) {
		c->len[sym[0]] = 1;
		return;
	}
	for (int i = 0; i < m; i++) {
		weight[i] = freq[sym[i]];
		done[i] = false;
	}
	int nodes = m;
	for (int k = 0; k < m - 1; k++) {
		int a = -1, b = -1;
		for (int i = 0; i < nodes; i++) {
			if (done[i])
				continue;
			if (a < 0 || weight[i] < weight[a]) {
				b = a;
				a = i;
			} else if (b < 0 || weight[i] < weight[b]) {
				b = i;
			}
		}
		done[a] = done[b] = true;
		weight[nodes] = weight[a] + weight[b];
		done[nodes] = false;
		parent[a] = parent[b] = nodes;
		nodes++;
	}
	/* Depths: the root is the last node. */
	int depth[576], count[33] = { 0 };
	depth[nodes - 1] = 0;
	for (int i = nodes - 2; i >= 0; i--)
		depth[i] = depth[parent[i]] + 1;
	for (int i = 0; i < m; i++)
		count[depth[i] < 32 ? depth[i] : 32]++;

	/* Limit to max_len, keeping the Kraft sum exactly 1. */
	for (int i = max_len + 1; i <= 32; i++) {
		count[max_len] += count[i];
		count[i] = 0;
	}
	uint32_t total = 0;
	for (int i = max_len; i > 0; i--)
		total += (uint32_t)count[i] << (max_len - i);
	while (total != 1u << max_len) {
		count[max_len]--;
		for (int i = max_len - 1; i > 0; i--) {
			if (count[i]) {
				count[i]--;
				count[i + 1] += 2;
				break;
			}
		}
		total--;
	}
	/* The shortest lengths to the most frequent symbols. */
	for (int i = 1; i < m; i++) {                   /* (insertion sort, by frequency) */
		int v = sym[i], j = i;
		while (j > 0 && freq[sym[j - 1]] < freq[v]) {
			sym[j] = sym[j - 1];
			j--;
		}
		sym[j] = v;
	}
	int k = 0;
	for (int len = 1; len <= max_len; len++)
		for (int i = 0; i < count[len]; i++)
			c->len[sym[k++]] = len;
}

/* ------------------------------------------------------------ symbols */

static const uint16_t len_base[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
				      35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
static const uint8_t len_extra[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
				      3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const uint16_t dist_base[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129,
				       193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097,
				       6145, 8193, 12289, 16385, 24577 };
static const uint8_t dist_extra[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7,
				       8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };

static int len_code(int len)
{
	int i = 28;
	while (len_base[i] > len)
		i--;
	return i;
}

static int dist_code(int dist)
{
	int i = 29;
	while (dist_base[i] > dist)
		i--;
	return i;
}

static void send_symbols(struct deflate *s, const struct code *lit, const struct code *dist)
{
	for (int i = 0; i < s->nsyms; i++) {
		int l = s->sym_len[i], d = s->sym_dist[i];
		if (d == 0) {
			put_bits(s, lit->bits[l], lit->len[l]);
			continue;
		}
		int lc = len_code(l), dc = dist_code(d);
		put_bits(s, lit->bits[257 + lc], lit->len[257 + lc]);
		put_bits(s, l - len_base[lc], len_extra[lc]);
		put_bits(s, dist->bits[dc], dist->len[dc]);
		put_bits(s, d - dist_base[dc], dist_extra[dc]);
	}
	put_bits(s, lit->bits[256], lit->len[256]);
}

/* The bits the symbols take with these codes (without the header). */
static uint64_t symbols_cost(const struct deflate *s, const struct code *lit, const struct code *dist)
{
	uint64_t bits = lit->len[256];
	for (int i = 0; i < 286; i++)
		bits += (uint64_t)s->lit_freq[i] * (lit->len[i] + (i >= 257 ? len_extra[i - 257] : 0));
	for (int i = 0; i < 30; i++)
		bits += (uint64_t)s->dist_freq[i] * (dist->len[i] + dist_extra[i]);
	return bits;
}

/* ------------------------------------------------------------ blocks */

/* The code lengths of a dynamic block, run-length coded (16, 17, 18). */
struct header {
	uint8_t rle[320], extra[320];
	int nrle, nlit, ndist;
	uint32_t cl_freq[19];
	struct code cl;
	int ncl;
};

static void make_header(struct header *h, const struct code *lit, const struct code *dist)
{
	static const uint8_t order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2,
					   14, 1, 15 };
	uint8_t lens[320];
	h->nlit = 286;
	while (h->nlit > 257 && !lit->len[h->nlit - 1])
		h->nlit--;
	h->ndist = 30;
	while (h->ndist > 1 && !dist->len[h->ndist - 1])
		h->ndist--;
	memcpy(lens, lit->len, h->nlit);
	memcpy(lens + h->nlit, dist->len, h->ndist);
	int n = h->nlit + h->ndist;
	h->nrle = 0;
	memset(h->cl_freq, 0, sizeof(h->cl_freq));
	for (int i = 0; i < n;) {
		int run = 1;
		while (i + run < n && lens[i + run] == lens[i])
			run++;
		int l = lens[i];
		if (l == 0 && run >= 3) {
			int r = run > 138 ? 138 : run;
			h->rle[h->nrle] = r >= 11 ? 18 : 17;
			h->extra[h->nrle++] = r >= 11 ? r - 11 : r - 3;
			i += r;
		} else if (l != 0 && run >= 4) {
			h->rle[h->nrle] = l;
			h->extra[h->nrle++] = 0;
			int r = run - 1 > 6 ? 6 : run - 1;
			h->rle[h->nrle] = 16;
			h->extra[h->nrle++] = r - 3;
			i += 1 + r;
		} else {
			h->rle[h->nrle] = l;
			h->extra[h->nrle++] = 0;
			i++;
		}
	}
	for (int i = 0; i < h->nrle; i++)
		h->cl_freq[h->rle[i]]++;
	make_lengths(&h->cl, h->cl_freq, 19, 7);
	assign_codes(&h->cl, 19);
	h->ncl = 19;
	while (h->ncl > 4 && !h->cl.len[order[h->ncl - 1]])
		h->ncl--;
}

static uint64_t header_cost(const struct header *h)
{
	uint64_t bits = 5 + 5 + 4 + 3 * h->ncl;
	for (int i = 0; i < h->nrle; i++) {
		int c = h->rle[i];
		bits += h->cl.len[c] + (c == 16 ? 2 : c == 17 ? 3 : c == 18 ? 7 : 0);
	}
	return bits;
}

static void send_header(struct deflate *s, const struct header *h)
{
	static const uint8_t order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2,
					   14, 1, 15 };
	put_bits(s, h->nlit - 257, 5);
	put_bits(s, h->ndist - 1, 5);
	put_bits(s, h->ncl - 4, 4);
	for (int i = 0; i < h->ncl; i++)
		put_bits(s, h->cl.len[order[i]], 3);
	for (int i = 0; i < h->nrle; i++) {
		int c = h->rle[i];
		put_bits(s, h->cl.bits[c], h->cl.len[c]);
		if (c >= 16)
			put_bits(s, h->extra[i], c == 16 ? 2 : c == 17 ? 3 : 7);
	}
}

static void fixed_codes(struct code *lit, struct code *dist)
{
	int i = 0;
	for (; i < 144; i++) lit->len[i] = 8;
	for (; i < 256; i++) lit->len[i] = 9;
	for (; i < 280; i++) lit->len[i] = 7;
	for (; i < 288; i++) lit->len[i] = 8;
	assign_codes(lit, 288);
	for (i = 0; i < 30; i++)
		dist->len[i] = 5;
	assign_codes(dist, 30);
}

/* Write the gathered block, as the smallest of dynamic, fixed and stored. */
static void flush_block(struct deflate *s, uint32_t end, bool last)
{
	static struct code lit, dist, flit, fdist;
	static struct header h;
	s->lit_freq[256] = 1;
	make_lengths(&lit, s->lit_freq, 286, 15);
	make_lengths(&dist, s->dist_freq, 30, 15);
	assign_codes(&lit, 286);
	assign_codes(&dist, 30);
	make_header(&h, &lit, &dist);
	fixed_codes(&flit, &fdist);

	uint32_t nbytes = end - s->block_start;
	uint64_t dyn = 3 + header_cost(&h) + symbols_cost(s, &lit, &dist);
	uint64_t fix = 3 + symbols_cost(s, &flit, &fdist);
	uint64_t raw = 3 + 7 + 32 + 8ull * nbytes + 40ull * (nbytes / 65535);
	if (raw <= dyn && raw <= fix) {
		/* Stored, in pieces of up to 65535 bytes. */
		uint32_t at = s->block_start;
		do {
			uint32_t n = end - at > 65535 ? 65535 : end - at;
			bool final = last && at + n == end;
			put_bits(s, final, 1);
			put_bits(s, 0, 2);
			align_byte(s);
			put_bits(s, n, 16);
			put_bits(s, ~n & 0xffff, 16);
			if (fwrite(s->buf + at, 1, n, s->out) != n)
				s->error = true;
			at += n;
		} while (at < end);
	} else if (fix <= dyn) {
		put_bits(s, last, 1);
		put_bits(s, 1, 2);
		send_symbols(s, &flit, &fdist);
	} else {
		put_bits(s, last, 1);
		put_bits(s, 2, 2);
		send_header(s, &h);
		send_symbols(s, &lit, &dist);
	}
	s->nsyms = 0;
	s->block_start = end;
	memset(s->lit_freq, 0, sizeof(s->lit_freq));
	memset(s->dist_freq, 0, sizeof(s->dist_freq));
}

static void add_literal(struct deflate *s, uint8_t c)
{
	s->sym_len[s->nsyms] = c;
	s->sym_dist[s->nsyms++] = 0;
	s->lit_freq[c]++;
}

static void add_match(struct deflate *s, int len, int dist)
{
	s->sym_len[s->nsyms] = len;
	s->sym_dist[s->nsyms++] = dist;
	s->lit_freq[257 + len_code(len)]++;
	s->dist_freq[dist_code(dist)]++;
}

/* ------------------------------------------------------------ matching */

static uint32_t hash3(const uint8_t *p)
{
	return ((p[0] << 10) ^ (p[1] << 5) ^ p[2]) & (HSIZE - 1);
}

/* Chain buf[pos] (with the two bytes after it) by its stream position. */
static void insert(struct deflate *s, uint32_t pos)
{
	uint64_t here = s->base + pos + 1;      /* (+1: 0 is the end of a chain) */
	uint32_t h = hash3(s->buf + pos);
	if (s->head[h] == here)
		return;                         /* (already in) */
	s->prev[(here - 1) & WMASK] = s->head[h];
	s->head[h] = here;
}

/* The longest match for buf[pos] within the window: its length (0: none). */
static int longest_match(struct deflate *s, uint32_t pos, int *dist_out)
{
	uint32_t avail = s->end - pos;
	if (avail < MIN_MATCH)
		return 0;
	int max_len = avail < MAX_MATCH ? avail : MAX_MATCH;
	uint64_t here = s->base + pos + 1;
	uint64_t cand = s->head[hash3(s->buf + pos)];
	int best = 0, chain = s->max_chain;
	const uint8_t *p = s->buf + pos;
	while (cand && cand < here && chain-- > 0) {
		uint64_t dist = here - cand;
		if (dist > WSIZE - MAX_MATCH || cand - 1 < s->base)
			break;
		const uint8_t *q = s->buf + (cand - 1 - s->base);
		if (q[best] == p[best] && q[0] == p[0]) {
			int len = 0;
			while (len < max_len && q[len] == p[len])
				len++;
			if (len > best) {
				best = len;
				*dist_out = dist;
				if (len == max_len)
					break;
			}
		}
		uint64_t next = s->prev[(cand - 1) & WMASK];
		if (next >= cand)
			break;                  /* (overwritten: the chain went out of the window) */
		cand = next;
	}
	return best >= MIN_MATCH ? best : 0;
}

/*
 * Read more input, first sliding the window down if the buffer is full;
 * a block still holding bytes that would go is written first.
 */
static void fill(struct deflate *s)
{
	if (s->end == BUFSIZE && s->start > WSIZE) {
		uint32_t shift = s->start - WSIZE;
		if (s->block_start < shift)
			flush_block(s, s->start, false);
		memmove(s->buf, s->buf + shift, s->end - shift);
		s->start -= shift;
		s->end -= shift;
		s->block_start -= shift;
		s->base += shift;
	}
	while (!s->in_eof && s->end < BUFSIZE) {
		size_t n = fread(s->buf + s->end, 1, BUFSIZE - s->end, s->in);
		if (n == 0) {
			s->in_eof = true;
			break;
		}
		s->sum->crc = crc32_update(s->sum->crc, s->buf + s->end, n);
		s->sum->size += n;
		s->end += n;
	}
}

/* Chain the positions a match covers after its first. */
static void insert_run(struct deflate *s, uint32_t pos, int len)
{
	for (int i = 1; i < len && s->end - (pos + i) >= MIN_MATCH; i++)
		insert(s, pos + i);
}

int deflate_stream(FILE *in, FILE *out, int level, struct flate_sum *sum)
{
	struct deflate *s = calloc(1, sizeof(*s));
	if (!s)
		return -1;
	s->in = in;
	s->out = out;
	s->sum = sum;
	if (level < 1)
		level = 1;
	if (level > 9)
		level = 9;
	static const int chains[10] = { 0, 4, 8, 16, 16, 32, 128, 256, 1024, 4096 };
	s->max_chain = chains[level];
	bool lazy = level >= 4;

	for (;;) {
		/*
		 * MAX_MATCH bytes ahead, so that a match can be found in full.
		 * (Asked before the end is tested: a match may take the last
		 * byte read, which is not the end of the input.)
		 */
		if (s->end - s->start < MAX_MATCH && !s->in_eof)
			fill(s);
		if (s->start >= s->end)
			break;
		if (s->nsyms >= BLOCK_SYMS - 2)
			flush_block(s, s->start, false);
		uint32_t pos = s->start;
		int dist = 0, len = longest_match(s, pos, &dist);
		if (s->end - pos >= MIN_MATCH)
			insert(s, pos);
		if (len && lazy && len < 32) {
			/* A longer match from the next byte: this byte goes as a literal. */
			int dist2 = 0, len2 = longest_match(s, pos + 1, &dist2);
			if (len2 > len) {
				add_literal(s, s->buf[pos]);
				s->start = pos + 1;
				continue;
			}
		}
		if (len) {
			add_match(s, len, dist);
			/* (At low levels, long matches are not chained inside.) */
			if (lazy || len <= 8)
				insert_run(s, pos, len);
			s->start = pos + len;
		} else {
			add_literal(s, s->buf[pos]);
			s->start = pos + 1;
		}
	}
	flush_block(s, s->start, true);
	align_byte(s);
	bool error = s->error || ferror(in);
	free(s);
	return error ? -1 : 0;
}
