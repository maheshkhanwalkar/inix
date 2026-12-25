/*
 * Partition tables.  A GPT disk has a protective MBR with one partition
 * of type 0xee; its header is at LBA 1 and points at the entry array.
 * Otherwise the four primary MBR entries are used (no extended ones).
 */
#include <stdlib.h>
#include <string.h>
#include "part.h"

struct mbr_entry {
	uint8_t status, chs_first[3], type, chs_last[3];
	uint32_t lba, count;
} __attribute__((packed));

struct gpt_header {
	char signature[8];              /* "EFI PART" */
	uint32_t revision, size, crc, reserved;
	uint64_t current_lba, backup_lba, first_usable, last_usable;
	uint8_t disk_guid[16];
	uint64_t entries_lba;
	uint32_t nentries, entry_size, entries_crc;
} __attribute__((packed));

struct gpt_entry {
	uint8_t type[16], unique[16];
	uint64_t first, last, attributes;
	uint16_t name[36];
} __attribute__((packed));

/* GUIDs as stored on disk (the first three fields little endian). */
static const struct {
	uint8_t guid[16];
	const char *name;
} gpt_types[] = {
	{ { 0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11,
	    0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b }, "efi" },
	{ { 0xaf, 0x3d, 0xc6, 0x0f, 0x83, 0x84, 0x72, 0x47,
	    0x8e, 0x79, 0x3d, 0x69, 0xd8, 0x47, 0x7d, 0xe4 }, "linux" },
	{ { 0xa2, 0xa0, 0xd0, 0xeb, 0xe5, 0xb9, 0x33, 0x44,
	    0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7 }, "msdata" },
	{ { 0x6d, 0xfd, 0x57, 0x06, 0xab, 0xa4, 0xc4, 0x43,
	    0x84, 0xe5, 0x09, 0x33, 0xc8, 0x4b, 0x4f, 0x4f }, "swap" },
};

static const char *mbr_type(uint8_t t)
{
	switch (t) {
	case 0x01: case 0x04: case 0x06: case 0x0b: case 0x0c: case 0x0e:
		return "fat";
	case 0x07: return "ntfs";
	case 0x82: return "swap";
	case 0x83: return "linux";
	case 0xef: return "efi";
	default:   return "unknown";
	}
}

static const char *gpt_type(const uint8_t *guid)
{
	for (size_t i = 0; i < sizeof(gpt_types) / sizeof(gpt_types[0]); i++)
		if (memcmp(guid, gpt_types[i].guid, 16) == 0)
			return gpt_types[i].name;
	return "unknown";
}

static int scan_gpt(int (*read)(void *, uint64_t, void *), void *ctx, unsigned ss,
		    uint8_t *sector, struct partition *parts, int max)
{
	struct gpt_header h;
	if (read(ctx, 1, sector) < 0)
		return 0;
	memcpy(&h, sector, sizeof(h));
	if (memcmp(h.signature, "EFI PART", 8) != 0 || h.entry_size < sizeof(struct gpt_entry) ||
	    h.entry_size > ss || ss % h.entry_size != 0)
		return 0;

	int n = 0;
	unsigned per_sector = ss / h.entry_size;
	for (uint32_t i = 0; i < h.nentries && n < max; i++) {
		if (i % per_sector == 0 && read(ctx, h.entries_lba + i / per_sector, sector) < 0)
			break;
		struct gpt_entry e;
		memcpy(&e, sector + (i % per_sector) * h.entry_size, sizeof(e));
		static const uint8_t unused[16];
		if (memcmp(e.type, unused, 16) == 0 || e.last < e.first)
			continue;
		parts[n] = (struct partition){ .start = e.first, .count = e.last - e.first + 1,
					       .type = gpt_type(e.type) };
		memcpy(parts[n++].guid, e.unique, 16);
	}
	return n;
}

int part_scan(int (*read)(void *ctx, uint64_t lba, void *buf), void *ctx,
	      unsigned sector_size, struct partition *parts, int max)
{
	uint8_t *sector = malloc(sector_size);
	int n = 0;

	if (!sector || read(ctx, 0, sector) < 0 || sector[510] != 0x55 || sector[511] != 0xaa)
		goto out;
	struct mbr_entry e[4];
	memcpy(e, sector + 446, sizeof(e));
	if (e[0].type == 0xee) {
		n = scan_gpt(read, ctx, sector_size, sector, parts, max);
		goto out;
	}
	for (int i = 0; i < 4 && n < max; i++) {
		/* Skip empty and extended (container) entries. */
		if (e[i].type == 0 || e[i].count == 0 ||
		    e[i].type == 0x05 || e[i].type == 0x0f || e[i].type == 0x85)
			continue;
		parts[n++] = (struct partition){ .start = e[i].lba, .count = e[i].count,
						 .type = mbr_type(e[i].type) };
	}
out:
	free(sector);
	return n;
}
