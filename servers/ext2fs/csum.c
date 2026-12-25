/*
 * Checksums.
 *
 * With metadata_csum every piece of metadata carries a CRC32C: the
 * superblock of itself, the rest seeded with csum_seed (from the UUID,
 * or kept in the superblock with INCOMPAT_CSUM_SEED) and, for what
 * belongs to an inode, the inode's number and generation too.  The CRC
 * is Linux's crc32c(): reflected Castagnoli, without the final xor.
 *
 * Older file systems with uninit_bg (RO_COMPAT_GDT_CSUM) only check
 * their group descriptors, with a CRC16.
 */
#include <string.h>
#include "ext2fs.h"

static uint32_t crc32c_table[256];
static uint16_t crc16_table[256];

/* The tables, made once at start (then only read, by any thread). */
void csum_init(void)
{
	for (uint32_t i = 0; i < 256; i++) {
		uint32_t c = i;
		uint16_t d = i;
		for (int k = 0; k < 8; k++) {
			c = c & 1 ? c >> 1 ^ 0x82f63b78 : c >> 1;
			d = d & 1 ? d >> 1 ^ 0xa001 : d >> 1;
		}
		crc32c_table[i] = c;
		crc16_table[i] = d;
	}
}

uint32_t crc32c(uint32_t crc, const void *buf, size_t len)
{
	const uint8_t *p = buf;
	while (len--)
		crc = crc32c_table[(crc ^ *p++) & 0xff] ^ crc >> 8;
	return crc;
}

uint32_t crc16(uint32_t crc, const void *buf, size_t len)
{
	const uint8_t *p = buf;
	crc &= 0xffff;
	while (len--)
		crc = crc16_table[(crc ^ *p++) & 0xff] ^ crc >> 8;
	return crc;
}

static const uint8_t zeros[8];

uint32_t super_csum(const struct ext2_super *s)
{
	return crc32c(~0u, s, offsetof(struct ext2_super, checksum));
}

uint16_t gd_csum(uint32_t g, const struct ext2_gd *gd)
{
	const size_t at = offsetof(struct ext2_gd, checksum);
	const uint8_t *p = (const void *)gd;
	if (metadata_csum) {
		uint32_t c = crc32c(csum_seed, &g, 4);
		c = crc32c(c, p, at);
		c = crc32c(c, zeros, 2);
		if (desc_size > at + 2)
			c = crc32c(c, p + at + 2, desc_size - at - 2);
		return c & 0xffff;
	}
	uint32_t c = crc16(~0u, sb.uuid, 16);
	c = crc16(c, &g, 4);
	c = crc16(c, p, at);
	if (has_incompat(INCOMPAT_64BIT) && desc_size > at + 2)
		c = crc16(c, p + at + 2, desc_size - at - 2);
	return c;
}

uint32_t inode_seed(uint32_t ino, uint32_t gen)
{
	return crc32c(crc32c(csum_seed, &ino, 4), &gen, 4);
}

/* Is the high half of the checksum there (in the large part of the inode)? */
static bool csum_hi(const uint8_t *raw)
{
	uint16_t extra;
	if (inode_size <= 128)
		return false;
	memcpy(&extra, raw + I_EXTRA_ISIZE, 2);
	return 128u + extra >= I_CHECKSUM_HI + 2;
}

/* Over the whole inode, its checksum fields taken as zeros. */
uint32_t inode_csum(uint32_t ino, const void *raw)
{
	const uint8_t *p = raw;
	const size_t lo = offsetof(struct ext2_inode, checksum_lo);
	uint32_t c = inode_seed(ino, ((const struct ext2_inode *)raw)->generation);
	c = crc32c(c, p, lo);
	c = crc32c(c, zeros, 2);
	c = crc32c(c, p + lo + 2, 128 - lo - 2);
	if (inode_size > 128) {
		size_t at = I_CHECKSUM_HI;
		c = crc32c(c, p + 128, at - 128);
		if (csum_hi(p)) {
			c = crc32c(c, zeros, 2);
			at += 2;
		}
		c = crc32c(c, p + at, inode_size - at);
	}
	return c;
}

/* (Only a file system made on Linux checksums its inodes.) */
static bool inode_csums(void)
{
	return metadata_csum && sb.creator_os == 0;
}

bool inode_csum_ok(uint32_t ino, const void *raw)
{
	if (!inode_csums())
		return true;
	const struct ext2_inode *in = raw;
	uint32_t c = inode_csum(ino, raw), stored = in->checksum_lo;
	if (csum_hi(raw)) {
		uint16_t hi;
		memcpy(&hi, (const uint8_t *)raw + I_CHECKSUM_HI, 2);
		stored |= (uint32_t)hi << 16;
	} else {
		c &= 0xffff;
	}
	return c == stored;
}

void inode_csum_set(uint32_t ino, void *raw)
{
	if (!inode_csums())
		return;
	uint32_t c = inode_csum(ino, raw);
	((struct ext2_inode *)raw)->checksum_lo = c;
	if (csum_hi(raw)) {
		uint16_t hi = c >> 16;
		memcpy((uint8_t *)raw + I_CHECKSUM_HI, &hi, 2);
	}
}

/* An extent block's checksum follows its last possible entry. */
static size_t extent_tail(const void *block)
{
	const struct ext4_extent_header *h = block;
	size_t at = sizeof(*h) + (size_t)h->max * sizeof(struct ext4_extent);
	return at + 4 <= bs ? at : 0;
}

static uint32_t node_seed(const struct fs_node *n)
{
	return inode_seed(n->ino, n->in.generation);
}

void extent_block_csum_set(const struct fs_node *n, void *block)
{
	size_t at = extent_tail(block);
	if (metadata_csum && at) {
		uint32_t c = crc32c(node_seed(n), block, at);
		memcpy((uint8_t *)block + at, &c, 4);
	}
}

bool extent_block_csum_ok(const struct fs_node *n, const void *block)
{
	size_t at = extent_tail(block);
	uint32_t stored;
	if (!metadata_csum || !at)
		return true;
	memcpy(&stored, (const uint8_t *)block + at, 4);
	return crc32c(node_seed(n), block, at) == stored;
}

/* The tail of a directory leaf block: an empty entry holding the checksum. */
bool dir_block_has_tail(const void *block)
{
	const struct ext2_dirent *t = (const void *)((const uint8_t *)block + bs - DIR_TAIL_SIZE);
	return t->inode == 0 && t->rec_len == DIR_TAIL_SIZE && t->name_len == 0 &&
	       t->file_type == DIR_TAIL_FT;
}

void dir_block_csum_set(const struct fs_node *dir, void *block)
{
	if (metadata_csum && dir_block_has_tail(block)) {
		uint32_t c = crc32c(node_seed(dir), block, bs - DIR_TAIL_SIZE);
		memcpy((uint8_t *)block + bs - 4, &c, 4);
	}
}

/* A block without a tail (an htree node) has no checksum of this kind. */
bool dir_block_csum_ok(const struct fs_node *dir, const void *block)
{
	uint32_t stored;
	if (!metadata_csum || !dir_block_has_tail(block))
		return true;
	memcpy(&stored, (const uint8_t *)block + bs - 4, 4);
	return crc32c(node_seed(dir), block, bs - DIR_TAIL_SIZE) == stored;
}

/* An extended attribute block: seeded with its block number. */
void xattr_block_csum_set(uint64_t blk, void *block)
{
	const size_t at = 0x10;
	if (!metadata_csum)
		return;
	memset((uint8_t *)block + at, 0, 4);
	uint32_t c = crc32c(crc32c(csum_seed, &blk, 8), block, bs);
	memcpy((uint8_t *)block + at, &c, 4);
}
