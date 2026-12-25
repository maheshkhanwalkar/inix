/* Partition tables (MBR and GPT). */
#ifndef _PART_H_
#define _PART_H_

#include <stdint.h>

struct partition {
	uint64_t start, count;          /* in sectors */
	const char *type;               /* "efi", "fat", "linux", ... */
	uint8_t guid[16];               /* GPT's unique partition GUID (MBR: zero) */
};

/*
 * Read the partition table of a disk through read(ctx, lba, buf), which
 * reads one sector.  Fills up to max partitions; returns how many.
 */
int part_scan(int (*read)(void *ctx, uint64_t lba, void *buf), void *ctx,
	      unsigned sector_size, struct partition *parts, int max);

#endif
