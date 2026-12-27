/*
 * The journal (JBD2, as ext3 and ext4 have it).
 *
 * The journal is a file (inode 8) holding a superblock and a circular
 * log of transactions: each is descriptor blocks, naming the file
 * system blocks whose new contents follow them in the log, then a
 * commit block; revoke blocks say that earlier copies of a block must
 * not be replayed.  Everything is big-endian.  Once a transaction is
 * committed, its blocks may be written in their places; the journal
 * superblock says where the oldest one not yet entirely written there
 * starts (0: none).
 *
 * Recovery, at mount, is jbd2's: find the last committed transaction,
 * collect the revoked blocks, write the rest in place.  With checksums
 * (v2, v3) a transaction whose descriptor or commit block is bad ends
 * the log, and a block whose copy is bad is not replayed.
 *
 * Writing, a transaction is the changes of the requests since the last
 * commit, which libfs asks for between requests: a few seconds after a
 * change, on fsync and sync, and as soon as the transaction would fill
 * half the log (journal_nearly_full).  The dirty metadata blocks, kept
 * in the cache until then, go to the start of the log, then the commit
 * block, then their places, and the log is marked empty again, with
 * the disk's cache flushed between the steps so that each is on the
 * medium before the next begins.  File data is written before (straight
 * to the disk, during the requests), as ext4's ordered mode has it; a
 * block freed is not reused before the commit that frees it (group.c).
 * So the log holds at most one transaction, which also makes revoking
 * unnecessary: an emptied log replays nothing over blocks reused since.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ext2fs.h"

#define JBD2_MAGIC      0xc03b3998
enum { JB_DESCRIPTOR = 1, JB_COMMIT, JB_SUPER_V1, JB_SUPER_V2, JB_REVOKE };

/* The journal superblock: offsets in its block. */
#define JS_BLOCKSIZE    0x0c
#define JS_MAXLEN       0x10
#define JS_FIRST        0x14
#define JS_SEQUENCE     0x18
#define JS_START        0x1c
#define JS_COMPAT       0x24
#define JS_INCOMPAT     0x28
#define JS_UUID         0x30
#define JS_CSUM_TYPE    0x50
#define JS_NUM_FC       0x54
#define JS_CHECKSUM     0xfc
#define JS_SIZE         1024

#define JC_CHECKSUM     0x01            /* compat: v1 checksums */
#define JI_REVOKE       0x01
#define JI_64BIT        0x02
#define JI_ASYNC_COMMIT 0x04
#define JI_CSUM_V2      0x08
#define JI_CSUM_V3      0x10
#define JI_FAST_COMMIT  0x20
#define JI_KNOWN        0x3f
#define JCSUM_CRC32C    4

#define TAG_ESCAPE      1               /* the block started with the magic number */
#define TAG_SAME_UUID   2               /* no UUID after this tag */
#define TAG_LAST        8

/* A commit block's checksum, and its time. */
#define JC_CSUM         0x10
#define JC_SEC          0x30

bool journaling;

static struct fs_node *jnode;           /* the journal's inode */
static uint8_t *jsb;                    /* its superblock's block */
static uint32_t jfirst, jend;           /* the log: blocks [jfirst, jend) */
static uint32_t jincompat, jcompat;
static uint32_t jseed;                  /* for checksums: from the journal's UUID */
static uint32_t jseq;                   /* the next transaction */

static uint32_t be32(const void *p)
{
	const uint8_t *b = p;
	return (uint32_t)b[0] << 24 | b[1] << 16 | b[2] << 8 | b[3];
}

static uint16_t be16(const void *p)
{
	const uint8_t *b = p;
	return b[0] << 8 | b[1];
}

static void put_be32(void *p, uint32_t v)
{
	uint8_t *b = p;
	b[0] = v >> 24;
	b[1] = v >> 16;
	b[2] = v >> 8;
	b[3] = v;
}

static void put_be16(void *p, uint16_t v)
{
	uint8_t *b = p;
	b[0] = v >> 8;
	b[1] = v;
}

static bool csums(void)
{
	return jincompat & (JI_CSUM_V2 | JI_CSUM_V3);
}

/* A block tag's size: with v3 checksums, or else with 64-bit block numbers or not. */
static unsigned tag_size(void)
{
	if (jincompat & JI_CSUM_V3)
		return 16;
	return jincompat & JI_64BIT ? 12 : 8;
}

/* Journal blocks are blocks of the journal file. */
static int jio(uint32_t lblk, void *buf, bool write)
{
	uint64_t pblk;
	int r = bmap(jnode, lblk, false, &pblk, NULL);
	if (r < 0)
		return r;
	if (!pblk)
		return -EIO;
	unsigned spb = bs / dev.sector_size;
	if (!write)
		return bdev_read(&dev, pblk * spb, spb, buf);
	return bdev_write(&dev, pblk * spb, spb, buf);
}

static uint32_t next_block(uint32_t blk)
{
	return blk + 1 == jend ? jfirst : blk + 1;
}

/* A block's checksum: over all of it, its checksum field taken as zero. */
static uint32_t block_csum(uint8_t *block, unsigned at, uint32_t seed, size_t len)
{
	uint8_t saved[4];
	memcpy(saved, block + at, 4);
	memset(block + at, 0, 4);
	uint32_t c = crc32c(seed, block, len);
	memcpy(block + at, saved, 4);
	return c;
}

static int jsb_write(void)
{
	if (csums())
		put_be32(jsb + JS_CHECKSUM, block_csum(jsb, JS_CHECKSUM, ~0u, JS_SIZE));
	return jio(0, jsb, true);
}

/* Read the journal superblock, and see whether we understand it. */
static int load(void)
{
	int r;
	if (jnode)
		return 0;
	if (sb.journal_dev || !sb.journal_inum)
		return -ENOTSUP;                /* an external journal */
	if (!(jnode = node_get(sb.journal_inum, &r)))
		return r;
	if (!(jsb = malloc(bs)))
		return -ENOMEM;
	if ((r = jio(0, jsb, false)) < 0)
		return r;
	uint32_t type = be32(jsb + 4);
	if (be32(jsb) != JBD2_MAGIC || (type != JB_SUPER_V1 && type != JB_SUPER_V2) ||
	    be32(jsb + JS_BLOCKSIZE) != bs)
		return -EIO;
	if (type == JB_SUPER_V2) {
		jcompat = be32(jsb + JS_COMPAT);
		jincompat = be32(jsb + JS_INCOMPAT);
	}
	if (jincompat & ~JI_KNOWN) {
		fprintf(stderr, "ext2fs: journal features %#x not supported\n", jincompat & ~JI_KNOWN);
		return -ENOTSUP;
	}
	if (csums()) {
		if (jsb[JS_CSUM_TYPE] != JCSUM_CRC32C ||
		    be32(jsb + JS_CHECKSUM) != block_csum(jsb, JS_CHECKSUM, ~0u, JS_SIZE)) {
			fprintf(stderr, "ext2fs: bad journal superblock checksum\n");
			return -EIO;
		}
	}
	jseed = crc32c(~0u, jsb + JS_UUID, 16);
	uint32_t maxlen = be32(jsb + JS_MAXLEN), fc = 0;
	if (jincompat & JI_FAST_COMMIT)
		fc = be32(jsb + JS_NUM_FC) ? be32(jsb + JS_NUM_FC) : 256;
	jfirst = be32(jsb + JS_FIRST);
	jend = maxlen - fc;
	if (jfirst < 1 || jfirst >= jend || maxlen > isize(&jnode->in) / bs)
		return -EIO;
	return 0;
}

/* ------------------------------------------------------------ recovery */

enum pass { SCAN, REVOKE, REPLAY };

static bool replay_ro;                  /* replay over the disk, in memory (bdev_overlay) */

static struct revoked {
	uint64_t blk;
	uint32_t seq;
} *revoked;
static size_t nrevoked, revoked_cap;

static void revoke(uint64_t blk, uint32_t seq)
{
	for (size_t i = 0; i < nrevoked; i++) {
		if (revoked[i].blk == blk) {
			if ((int32_t)(seq - revoked[i].seq) > 0)
				revoked[i].seq = seq;
			return;
		}
	}
	if (nrevoked == revoked_cap) {
		size_t cap = revoked_cap ? 2 * revoked_cap : 64;
		struct revoked *v = realloc(revoked, cap * sizeof(*v));
		if (!v)
			return;
		revoked = v;
		revoked_cap = cap;
	}
	revoked[nrevoked++] = (struct revoked){ blk, seq };
}

/* Revoked for transaction seq: by a revoke in it or a later one. */
static bool is_revoked(uint64_t blk, uint32_t seq)
{
	for (size_t i = 0; i < nrevoked; i++)
		if (revoked[i].blk == blk)
			return (int32_t)(revoked[i].seq - seq) >= 0;
	return false;
}

static bool tail_ok(uint8_t *block)
{
	return !csums() || be32(block + bs - 4) == block_csum(block, bs - 4, jseed, bs);
}

static bool tag_csum_ok(const uint8_t *tag, const uint8_t *data, uint32_t seq)
{
	uint8_t s[4];
	if (!csums())
		return true;
	put_be32(s, seq);
	uint32_t c = crc32c(crc32c(jseed, s, 4), data, bs);
	if (jincompat & JI_CSUM_V3)
		return be32(tag + 12) == c;
	return be16(tag + 4) == (c & 0xffff);
}

/* One pass over the log, from transaction 'seq' at block 'blk' to *end (found by SCAN). */
static int walk(enum pass pass, uint32_t blk, uint32_t seq, uint32_t *end)
{
	uint8_t *buf = malloc(bs), *data = malloc(bs);
	unsigned spb = bs / dev.sector_size;
	uint32_t seen = 0, bad = 0;
	int r = 0;

	if (!buf || !data) {
		r = -ENOMEM;
		goto out;
	}
	while (pass == SCAN || seq != *end) {
		if (seen++ > jend - jfirst)
			break;                  /* round the whole log: no end found */
		if ((r = jio(blk, buf, false)) < 0)
			goto out;
		if (be32(buf) != JBD2_MAGIC || be32(buf + 8) != seq)
			break;
		uint32_t type = be32(buf + 4);
		blk = next_block(blk);
		if (type == JB_DESCRIPTOR) {
			if (!tail_ok(buf))
				break;
			unsigned off = 12, limit = bs - (csums() ? 4 : 0);
			while (off + tag_size() <= limit) {
				const uint8_t *tag = buf + off;
				uint32_t flags = jincompat & JI_CSUM_V3 ? be32(tag + 4) : be16(tag + 6);
				uint64_t fsblk = be32(tag);
				if (jincompat & JI_64BIT)
					fsblk |= (uint64_t)be32(tag + 8) << 32;
				if (pass == REPLAY && !is_revoked(fsblk, seq)) {
					if ((r = jio(blk, data, false)) < 0)
						goto out;
					if (!tag_csum_ok(tag, data, seq) || fsblk >= nblocks) {
						bad++;
					} else {
						if (flags & TAG_ESCAPE)
							put_be32(data, JBD2_MAGIC);
						binval(fsblk, 1);
						r = replay_ro ? bdev_overlay(&dev, fsblk * spb, spb, data)
							      : bdev_write(&dev, fsblk * spb, spb, data);
						if (r < 0)
							goto out;
					}
				}
				seen++;
				blk = next_block(blk);
				off += tag_size() + (flags & TAG_SAME_UUID ? 0 : 16);
				if (flags & TAG_LAST)
					break;
			}
		} else if (type == JB_COMMIT) {
			if (csums() && be32(buf + JC_CSUM) != block_csum(buf, JC_CSUM, jseed, bs))
				break;
			seq++;
		} else if (type == JB_REVOKE) {
			if (pass == REVOKE && tail_ok(buf)) {
				unsigned size = jincompat & JI_64BIT ? 8 : 4, used = be32(buf + 12);
				for (unsigned off = 16; off + size <= used && off + size <= bs; off += size) {
					uint64_t b = be32(buf + off);
					if (size == 8)
						b = b << 32 | be32(buf + off + 4);
					revoke(b, seq);
				}
			}
		} else {
			break;
		}
	}
	if (pass == SCAN)
		*end = seq;
	if (bad)
		fprintf(stderr, "ext2fs: journal: %u blocks with bad checksums not replayed\n", bad);
out:
	free(buf);
	free(data);
	return r;
}

/*
 * Replay the committed transactions in the journal, and empty it.  Or,
 * read-only, replay them in memory: reads of the blocks they hold give
 * what they hold, and the disk, journal and all, is left as it is (for
 * whoever mounts it writable next to recover).
 */
int journal_recover(bool readonly)
{
	int r = load();
	if (r < 0)
		return r;
	replay_ro = readonly;
	uint32_t start = be32(jsb + JS_START), seq = be32(jsb + JS_SEQUENCE), end = seq;
	if (start) {
		if (start < jfirst || start >= jend)
			return -EIO;
		if ((r = walk(SCAN, start, seq, &end)) < 0 ||
		    (r = walk(REVOKE, start, seq, &end)) < 0 ||
		    (r = walk(REPLAY, start, seq, &end)) < 0)
			return r;
		fprintf(stderr, "ext2fs: journal: replayed %u transactions%s\n", end - seq,
			readonly ? " in memory (read-only)" : "");
		if (jincompat & JI_FAST_COMMIT)
			fprintf(stderr, "ext2fs: journal: fast commits are not replayed\n");
	}
	free(revoked);
	revoked = NULL;
	nrevoked = revoked_cap = 0;
	if (readonly)
		return 0;
	put_be32(jsb + JS_START, 0);
	put_be32(jsb + JS_SEQUENCE, end + 1);
	if ((r = bdev_sync(&dev)) < 0 || (r = jsb_write()) < 0)
		return r;
	return bdev_sync(&dev);
}

/* ------------------------------------------------------------- writing */

int journal_open(void)
{
	int r = load();
	if (r < 0)
		return r;
	if (be32(jsb + JS_START) != 0)
		return -EIO;                    /* recovery was not done */
	if (jcompat & JC_CHECKSUM)
		return -ENOTSUP;                /* v1 checksums: not written */
	jseq = be32(jsb + JS_SEQUENCE);
	journaling = true;
	bcache_keep_dirty(true);
	return 0;
}

/* Write a descriptor and the blocks it names (from *b on, k of them) at log block 'at'. */
static int log_blocks(uint32_t at, struct buf **b, unsigned k, uint8_t *desc, uint8_t *copy)
{
	int r;
	memset(desc, 0, bs);
	put_be32(desc, JBD2_MAGIC);
	put_be32(desc + 4, JB_DESCRIPTOR);
	put_be32(desc + 8, jseq);
	unsigned off = 12;
	for (unsigned i = 0; i < k; i++, *b = bdirty_next(*b)) {
		uint32_t flags = (i ? TAG_SAME_UUID : 0) | (i == k - 1 ? TAG_LAST : 0);
		memcpy(copy, (*b)->data, bs);
		if (be32(copy) == JBD2_MAGIC) {
			memset(copy, 0, 4);     /* it would look like a journal block */
			flags |= TAG_ESCAPE;
		}
		uint8_t *tag = desc + off, s[4];
		put_be32(s, jseq);
		uint32_t c = crc32c(crc32c(jseed, s, 4), copy, bs);
		put_be32(tag, (*b)->blkno);
		if (jincompat & JI_CSUM_V3) {
			put_be32(tag + 4, flags);
			put_be32(tag + 8, (*b)->blkno >> 32);
			put_be32(tag + 12, c);
		} else {
			put_be16(tag + 4, csums() ? c : 0);
			put_be16(tag + 6, flags);
			if (jincompat & JI_64BIT)
				put_be32(tag + 8, (*b)->blkno >> 32);
		}
		off += tag_size();
		if (!(flags & TAG_SAME_UUID)) {
			memcpy(desc + off, jsb + JS_UUID, 16);
			off += 16;
		}
		if ((r = jio(at + 1 + i, copy, true)) < 0)
			return r;
	}
	if (csums())
		put_be32(desc + bs - 4, block_csum(desc, bs - 4, jseed, bs));
	return jio(at, desc, true);
}

/* The descriptor blocks for n blocks, and the commit block. */
static unsigned overhead(unsigned n)
{
	unsigned per_desc = (bs - 12 - (csums() ? 4 : 0) - 16) / tag_size();
	return (n + per_desc - 1) / per_desc + 1;
}

/*
 * Would a commit now fill more than half the log?  Then it is due: the
 * next request's changes must still fit with what is there.
 */
bool journal_nearly_full(void)
{
	unsigned n = bdirty_count();
	return n + overhead(n) > (jend - jfirst) / 2;
}

/* Commit the dirty blocks as one transaction, and write them in place. */
int journal_commit(void)
{
	static bool warned;
	unsigned n = 0;
	int r;

	for (struct buf *b = bdirty_next(NULL); b; b = bdirty_next(b))
		n++;
	if (n == 0)
		return 0;
	unsigned per_desc = (bs - 12 - (csums() ? 4 : 0) - 16) / tag_size();
	if (n + overhead(n) > jend - jfirst) {
		if (!warned)
			fprintf(stderr, "ext2fs: a change too large for the journal: not journaled\n");
		warned = true;
		return bflush();
	}

	uint8_t *desc = malloc(bs), *copy = malloc(bs);
	if (!desc || !copy) {
		r = -ENOMEM;
		goto out;
	}
	/* 1. The blocks, behind their descriptors. */
	uint32_t at = jfirst;
	struct buf *b = bdirty_next(NULL);
	for (unsigned left = n; left > 0;) {
		unsigned k = left < per_desc ? left : per_desc;
		if ((r = log_blocks(at, &b, k, desc, copy)) < 0)
			goto out;
		at += 1 + k;
		left -= k;
	}
	if ((r = bdev_sync(&dev)) < 0)
		goto out;

	/* 2. The commit block, and the journal superblock pointing at the transaction. */
	memset(desc, 0, bs);
	put_be32(desc, JBD2_MAGIC);
	put_be32(desc + 4, JB_COMMIT);
	put_be32(desc + 8, jseq);
	put_be32(desc + JC_SEC + 4, now());
	if (csums())
		put_be32(desc + JC_CSUM, block_csum(desc, JC_CSUM, jseed, bs));
	put_be32(jsb + JS_START, jfirst);
	put_be32(jsb + JS_SEQUENCE, jseq);
	if ((r = jio(at, desc, true)) < 0 || (r = jsb_write()) < 0 || (r = bdev_sync(&dev)) < 0)
		goto out;

	/* 3. The blocks in their places; 4. the log empty again. */
	if ((r = bflush()) < 0 || (r = bdev_sync(&dev)) < 0)
		goto out;
	put_be32(jsb + JS_START, 0);
	put_be32(jsb + JS_SEQUENCE, ++jseq);
	if ((r = jsb_write()) == 0)
		r = bdev_sync(&dev);
out:
	free(desc);
	free(copy);
	return r;
}
