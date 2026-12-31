/*
 * gpt: show and edit GUID partition tables.
 *
 *   gpt show device
 *   gpt create [-f] device
 *   gpt add [-t type] [-b start] [-s size] [-l label] device
 *   gpt remove -i index device
 *
 * The device is a disk (/srv/blk/sd0) or a disk image file.  create
 * writes an empty table (and a protective MBR); add puts a partition in
 * the first free space that holds it (all of it, without -s), aligned to
 * 1 MiB; remove takes one out.  Each change writes both copies of the
 * table, the primary after the backup.
 *
 * Types are efi, linux, msdata (FAT and NTFS) and swap, or a GUID.
 * Sizes and starts are sectors, or bytes with K, M or G.
 *
 * After a change the disk reads its partitions again (BLK_RESCAN), and
 * they are there as blk/<disk>p1, ...; unless something on it is in use
 * (mounted), when that waits for the next start.
 */
#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <inix/server.h>
#include <sys/random.h>

#define NENTRIES   128
#define ENTRY_SIZE 128
#define ALIGN      (1024 * 1024)        /* bytes */

struct header {
	char signature[8];
	uint32_t revision, size, crc, reserved;
	uint64_t my_lba, alt_lba, first_usable, last_usable;
	uint8_t disk_guid[16];
	uint64_t entries_lba;
	uint32_t nentries, entry_size, entries_crc;
} __attribute__((packed));

struct entry {
	uint8_t type[16], unique[16];
	uint64_t first, last, attributes;
	uint16_t name[36];
} __attribute__((packed));

static const struct {
	const char *name;
	const char *guid;
} types[] = {
	{ "efi", "C12A7328-F81F-11D2-BA4B-00A0C93EC93B" },
	{ "linux", "0FC63DAF-8483-4772-8E79-3D69D8477DE4" },
	{ "msdata", "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7" },
	{ "swap", "0657FD6D-A4AB-43C4-84E5-0933C84B4F4F" },
};

static int fd;
static const char *device;
static uint64_t ss = 512, nsectors;     /* sector size, sectors on the device */
static struct header hdr;
static struct entry entries[NENTRIES];

static void die(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));
static void die(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fprintf(stderr, "gpt: ");
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
	exit(1);
}

/* ------------------------------------------------------------ CRC32 (IEEE) */

static uint32_t crc32(const void *data, size_t n)
{
	static uint32_t table[256];
	if (!table[1]) {
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t c = i;
			for (int k = 0; k < 8; k++)
				c = c & 1 ? 0xedb88320 ^ (c >> 1) : c >> 1;
			table[i] = c;
		}
	}
	const uint8_t *p = data;
	uint32_t c = 0xffffffff;
	while (n--)
		c = table[(c ^ *p++) & 0xff] ^ (c >> 8);
	return c ^ 0xffffffff;
}

/* ------------------------------------------------------------ GUIDs */

/* "C12A7328-F81F-11D2-BA4B-00A0C93EC93B" into its on-disk form. */
static bool parse_guid(const char *s, uint8_t *g)
{
	uint8_t b[16];
	int n = 0;
	for (; *s && n < 16; s++) {
		if (*s == '-')
			continue;
		if (!isxdigit((unsigned char)s[0]) || !isxdigit((unsigned char)s[1]))
			return false;
		char hex[3] = { s[0], s[1], 0 };
		b[n++] = strtoul(hex, NULL, 16);
		s++;
	}
	if (n != 16 || *s)
		return false;
	/* The first three fields are little endian. */
	static const int order[16] = { 3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15 };
	for (int i = 0; i < 16; i++)
		g[i] = b[order[i]];
	return true;
}

static void format_guid(const uint8_t *g, char *s)
{
	sprintf(s, "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
		g[3], g[2], g[1], g[0], g[5], g[4], g[7], g[6], g[8], g[9], g[10], g[11], g[12],
		g[13], g[14], g[15]);
}

static void random_guid(uint8_t *g)
{
	if (getrandom(g, 16, 0) != 16)
		die("no random numbers: %s", strerror(errno));
	g[7] = (g[7] & 0x0f) | 0x40;    /* version 4 (byte 7: the high byte of field 3) */
	g[8] = (g[8] & 0x3f) | 0x80;    /* the variant */
}

static bool is_zero(const uint8_t *g)
{
	for (int i = 0; i < 16; i++)
		if (g[i])
			return false;
	return true;
}

static const char *type_name(const uint8_t *g)
{
	static char buf[40];
	for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
		uint8_t t[16];
		parse_guid(types[i].guid, t);
		if (!memcmp(t, g, 16))
			return types[i].name;
	}
	format_guid(g, buf);
	return buf;
}

/* ------------------------------------------------------------ the device */

static void read_at(uint64_t lba, void *buf, size_t n)
{
	if (pread(fd, buf, n, lba * ss) != (ssize_t)n)
		die("%s: reading sector %llu: %s", device, (unsigned long long)lba,
		    errno ? strerror(errno) : "short read");
}

static void write_at(uint64_t lba, const void *buf, size_t n)
{
	if (pwrite(fd, buf, n, lba * ss) != (ssize_t)n)
		die("%s: writing sector %llu: %s", device, (unsigned long long)lba,
		    errno ? strerror(errno) : "short write");
}

/*
 * After a change: the disk reads its partitions again, if nothing on it
 * is in use (else it does when it is next found, at a restart).
 */
static void rescan(void)
{
	struct stat st;
	if (fstat(fd, &st) < 0 || !S_ISBLK(st.st_mode))
		return;
	int r = blk_rescan_fd(fd);
	if (r == -EBUSY)
		fprintf(stderr, "gpt: %s is in use: its partitions change at the next restart\n",
			device);
	else if (r < 0 && r != -ENOTTY)
		fprintf(stderr, "gpt: %s: reading its partitions again: %s\n", device, strerror(-r));
}

static void open_device(bool write)
{
	fd = open(device, write ? O_RDWR : O_RDONLY);
	if (fd < 0)
		die("%s: %s", device, strerror(errno));
	struct stat st;
	if (fstat(fd, &st) < 0)
		die("%s: %s", device, strerror(errno));
	if (S_ISBLK(st.st_mode) && st.st_blksize >= 512)
		ss = st.st_blksize;
	nsectors = st.st_size / ss;
	if (nsectors < 2 * (2 + NENTRIES * ENTRY_SIZE / 512) + 1)
		die("%s: too small for a GPT", device);
}

static uint64_t entry_sectors(void)
{
	return (NENTRIES * ENTRY_SIZE + ss - 1) / ss;
}

/* Read and check the header at lba, and its entries; false if it is bad. */
static bool load_copy(uint64_t lba)
{
	uint8_t *buf = malloc(ss);
	read_at(lba, buf, ss);
	memcpy(&hdr, buf, sizeof(hdr));
	free(buf);
	if (memcmp(hdr.signature, "EFI PART", 8) || hdr.size < 92 || hdr.size > ss ||
	    hdr.entry_size != ENTRY_SIZE || hdr.nentries == 0 || hdr.nentries > NENTRIES)
		return false;
	uint32_t crc = hdr.crc;
	hdr.crc = 0;
	uint8_t raw[512] = { 0 };
	memcpy(raw, &hdr, sizeof(hdr));
	if (crc32(raw, hdr.size) != crc)
		return false;
	hdr.crc = crc;
	memset(entries, 0, sizeof(entries));
	read_at(hdr.entries_lba, entries, hdr.nentries * ENTRY_SIZE);
	return crc32(entries, hdr.nentries * ENTRY_SIZE) == hdr.entries_crc;
}

static void load(void)
{
	if (load_copy(1))
		return;
	if (load_copy(nsectors - 1)) {
		fprintf(stderr, "gpt: %s: the primary table is bad; using the backup\n", device);
		return;
	}
	die("%s: no GPT (gpt create makes one)", device);
}

/* Write the backup table, then the primary, and the protective MBR. */
static void store(void)
{
	uint64_t es = entry_sectors();
	hdr.nentries = NENTRIES;
	hdr.entry_size = ENTRY_SIZE;
	hdr.entries_crc = crc32(entries, sizeof(entries));
	uint8_t *buf = calloc(1, ss);

	for (int copy = 1; copy >= 0; copy--) {
		struct header h = hdr;
		h.my_lba = copy ? nsectors - 1 : 1;
		h.alt_lba = copy ? 1 : nsectors - 1;
		h.entries_lba = copy ? nsectors - 1 - es : 2;
		h.crc = 0;
		memset(buf, 0, ss);
		memcpy(buf, &h, sizeof(h));
		h.crc = crc32(buf, h.size);
		memcpy(buf, &h, sizeof(h));
		write_at(h.entries_lba, entries, sizeof(entries));
		write_at(h.my_lba, buf, ss);
	}
	/* The protective MBR: one partition of type 0xee over the disk. */
	memset(buf, 0, ss);
	uint8_t *p = buf + 446;
	uint64_t size = nsectors - 1 > 0xffffffff ? 0xffffffff : nsectors - 1;
	p[1] = 0x00, p[2] = 0x02, p[3] = 0x00;          /* (CHS 0/0/2) */
	p[4] = 0xee;
	p[5] = p[6] = p[7] = 0xff;
	p[8] = 1;
	p[12] = size, p[13] = size >> 8, p[14] = size >> 16, p[15] = size >> 24;
	buf[510] = 0x55;
	buf[511] = 0xaa;
	write_at(0, buf, ss);
	free(buf);
	if (fsync(fd) < 0 && errno != EINVAL && errno != ENOSYS)
		die("%s: %s", device, strerror(errno));
}

/* ------------------------------------------------------------ commands */

static void show(void)
{
	char guid[40];
	format_guid(hdr.disk_guid, guid);
	printf("%s: %llu sectors of %llu bytes, disk %s\n", device, (unsigned long long)nsectors,
	       (unsigned long long)ss, guid);
	printf("%5s %12s %12s %10s  %-8s %s\n", "INDEX", "START", "END", "SIZE(MiB)", "TYPE",
	       "LABEL");
	for (int i = 0; i < NENTRIES; i++) {
		struct entry *e = &entries[i];
		if (is_zero(e->type))
			continue;
		char label[37];
		int n = 0;
		for (int k = 0; k < 36 && e->name[k]; k++)
			label[n++] = e->name[k] < 128 ? e->name[k] : '?';
		label[n] = '\0';
		printf("%5d %12llu %12llu %10llu  %-8s %s\n", i + 1, (unsigned long long)e->first,
		       (unsigned long long)e->last,
		       (unsigned long long)((e->last - e->first + 1) * ss >> 20), type_name(e->type),
		       label);
	}
}

static void create(bool force)
{
	if (!force && (load_copy(1) || load_copy(nsectors - 1)))
		die("%s has a table already (-f replaces it)", device);
	memset(&hdr, 0, sizeof(hdr));
	memcpy(hdr.signature, "EFI PART", 8);
	hdr.revision = 0x00010000;
	hdr.size = 92;
	hdr.first_usable = 2 + entry_sectors();
	hdr.last_usable = nsectors - 2 - entry_sectors();
	random_guid(hdr.disk_guid);
	memset(entries, 0, sizeof(entries));
	store();
}

/* "2048" sectors, or "1M" bytes; 0 if not given. */
static uint64_t sectors_of(const char *s)
{
	if (!s)
		return 0;
	char *end;
	unsigned long long v = strtoull(s, &end, 10);
	uint64_t mult = 0;
	switch (*end) {
	case '\0': return v;
	case 'K': case 'k': mult = 1ull << 10; break;
	case 'M': case 'm': mult = 1ull << 20; break;
	case 'G': case 'g': mult = 1ull << 30; break;
	case 'T': case 't': mult = 1ull << 40; break;
	default: die("bad size: %s", s);
	}
	if (end[1])
		die("bad size: %s", s);
	return (v * mult + ss - 1) / ss;
}

/* Is [first, last] clear of every partition? */
static bool is_free(uint64_t first, uint64_t last)
{
	for (int i = 0; i < NENTRIES; i++)
		if (!is_zero(entries[i].type) && first <= entries[i].last && last >= entries[i].first)
			return false;
	return first >= hdr.first_usable && last <= hdr.last_usable && first <= last;
}

static void add(const char *type, const char *start_s, const char *size_s, const char *label)
{
	uint8_t guid[16] = { 0 };
	for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++)
		if (!strcmp(type, types[i].name))
			parse_guid(types[i].guid, guid);
	if (is_zero(guid) && !parse_guid(type, guid))
		die("unknown type: %s (efi, linux, msdata, swap, or a GUID)", type);
	int slot = 0;
	while (slot < NENTRIES && !is_zero(entries[slot].type))
		slot++;
	if (slot == NENTRIES)
		die("the table is full");

	uint64_t align = ALIGN / ss, start = sectors_of(start_s), size = sectors_of(size_s);
	uint64_t first = 0, last = 0;
	if (start) {
		first = start;
		last = size ? start + size - 1 : hdr.last_usable;
		/* (Without -s: up to the next partition.) */
		for (int i = 0; !size && i < NENTRIES; i++)
			if (!is_zero(entries[i].type) && entries[i].first > first && entries[i].first - 1 < last)
				last = entries[i].first - 1;
		if (!is_free(first, last))
			die("sectors %llu to %llu are not free", (unsigned long long)first,
			    (unsigned long long)last);
	} else {
		/* The first aligned free space that holds it: try after each partition. */
		bool found = false;
		for (int i = -1; i < NENTRIES && !found; i++) {
			if (i >= 0 && is_zero(entries[i].type))
				continue;
			uint64_t from = i < 0 ? hdr.first_usable : entries[i].last + 1;
			from = (from + align - 1) / align * align;
			uint64_t to = hdr.last_usable;
			for (int j = 0; j < NENTRIES; j++)
				if (!is_zero(entries[j].type) && entries[j].first >= from && entries[j].first - 1 < to)
					to = entries[j].first - 1;
			if (to < from || !is_free(from, to))
				continue;
			if (size ? to - from + 1 < size : false)
				continue;
			first = from;
			last = size ? from + size - 1 : to;
			found = true;
		}
		if (!found)
			die("no free space%s", size ? " that large" : "");
	}
	struct entry *e = &entries[slot];
	memset(e, 0, sizeof(*e));
	memcpy(e->type, guid, 16);
	random_guid(e->unique);
	e->first = first;
	e->last = last;
	for (int k = 0; label && k < 36 && label[k]; k++)
		e->name[k] = (unsigned char)label[k];
	store();
	printf("%s: partition %d, sectors %llu to %llu\n", device, slot + 1,
	       (unsigned long long)first, (unsigned long long)last);
}

static void usage(void)
{
	fprintf(stderr, "usage: gpt show device\n"
			"       gpt create [-f] device\n"
			"       gpt add [-t type] [-b start] [-s size] [-l label] device\n"
			"       gpt remove -i index device\n");
	exit(2);
}

int main(int argc, char **argv)
{
	if (argc < 2)
		usage();
	const char *cmd = argv[1];
	const char *type = "linux", *start = NULL, *size = NULL, *label = NULL;
	int index = 0, c;
	bool force = false;

	optind = 2;
	while ((c = getopt(argc, argv, "ft:b:s:l:i:")) != -1) {
		switch (c) {
		case 'f': force = true; break;
		case 't': type = optarg; break;
		case 'b': start = optarg; break;
		case 's': size = optarg; break;
		case 'l': label = optarg; break;
		case 'i': index = atoi(optarg); break;
		default: usage();
		}
	}
	if (optind != argc - 1)
		usage();
	device = argv[optind];

	if (!strcmp(cmd, "show")) {
		open_device(false);
		load();
		show();
	} else if (!strcmp(cmd, "create")) {
		open_device(true);
		create(force);
	} else if (!strcmp(cmd, "add")) {
		open_device(true);
		load();
		add(type, start, size, label);
	} else if (!strcmp(cmd, "remove")) {
		open_device(true);
		load();
		if (index < 1 || index > NENTRIES || is_zero(entries[index - 1].type))
			die("no partition %d", index);
		memset(&entries[index - 1], 0, sizeof(entries[0]));
		store();
	} else {
		usage();
	}
	if (strcmp(cmd, "show"))
		rescan();
	return 0;
}
