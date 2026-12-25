/*
 * Deflate (RFC 1951) streams, for gzip and tar: from one stdio stream
 * to another, keeping the CRC-32 and length of the uncompressed data.
 */
#ifndef DEFLATE_H
#define DEFLATE_H

#include <stdint.h>
#include <stdio.h>

struct flate_sum {
	uint32_t crc;           /* CRC-32 of the uncompressed bytes */
	uint64_t size;          /* and their number */
};

/* Compress all of in to out at level 1 (fast) to 9 (small); 0 or -1. */
int deflate_stream(FILE *in, FILE *out, int level, struct flate_sum *sum);

/*
 * Decompress one deflate stream from in to out; 0, or -1 with *err
 * saying why.  It reads no further than the stream's end (as near as a
 * byte), so a trailer that follows can be read next.
 */
int inflate_stream(FILE *in, FILE *out, struct flate_sum *sum, const char **err);

uint32_t crc32_update(uint32_t crc, const void *buf, size_t n);

#endif
