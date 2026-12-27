/*
 * mkfs.fat: make a FAT file system.
 *
 *   mkfs.fat [-Iq] [-F 12|16|32] [-n label] [-s sectors-per-cluster] device
 *
 * FAT12 below 16 MiB, FAT16 below 512 MiB, FAT32 above, unless -F says;
 * the cluster size is Microsoft's for the size, unless -s says.  The
 * type is what the cluster count makes it (under 4085 clusters FAT12,
 * under 65525 FAT16, else FAT32), as readers decide it, so a type that
 * the size cannot have is refused.  Two FATs; FAT32 has its FSInfo
 * sector and a copy of the boot sector at sector 6, and its root
 * directory in cluster 2.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <inix/server.h>

static int fd;
static const char *device;
static uint32_t ss = 512;               /* bytes a sector */

static void die(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));
static void die(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fprintf(stderr, "mkfs.fat: ");
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
	exit(1);
}

static void write_at(uint64_t sector, const void *buf, size_t n)
{
	const uint8_t *p = buf;
	uint64_t off = sector * ss;
	while (n > 0) {
		ssize_t w = pwrite(fd, p, n, off);
		if (w <= 0)
			die("%s: writing at sector %llu: %s", device, (unsigned long long)(off / ss),
			    w < 0 ? strerror(errno) : "nothing written");
		p += w;
		off += w;
		n -= w;
	}
}

static void zero_sectors(uint64_t sector, uint64_t n)
{
	static uint8_t zeros[65536];
	uint64_t per = sizeof(zeros) / ss;
	while (n > 0) {
		uint64_t k = n < per ? n : per;
		write_at(sector, zeros, k * ss);
		sector += k;
		n -= k;
	}
}

static void put16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static void put32(uint8_t *p, uint32_t v) { put16(p, v); put16(p + 2, v >> 16); }

/* Microsoft's cluster sizes (in 512-byte sectors) for a volume of n such sectors. */
static uint32_t default_spc(int type, uint64_t n)
{
	if (type == 16)
		return n <= 262144 ? 4 : n <= 524288 ? 8 : n <= 1048576 ? 16 : n <= 2097152 ? 32 : 64;
	if (type == 32)
		return n <= 532480 ? 1 : n <= 16777216 ? 8 : n <= 33554432 ? 16 :
		       n <= 67108864 ? 32 : 64;
	/* FAT12: the smallest that keeps it under 4085 clusters. */
	uint32_t spc = 1;
	while (spc < 128 && n / spc >= 4085)
		spc *= 2;
	return spc;
}

struct geometry {
	int type;
	uint32_t spc, reserved, root_entries, root_sectors, fat_sectors;
	uint64_t clusters;
};

/* The FATs' size and the clusters, which each depend on the other. */
static void compute(struct geometry *g, uint64_t total)
{
	g->reserved = g->type == 32 ? 32 : 1;
	g->root_entries = g->type == 32 ? 0 : 512;
	g->root_sectors = (g->root_entries * 32 + ss - 1) / ss;
	g->fat_sectors = 1;
	for (;;) {
		uint64_t meta = g->reserved + 2ull * g->fat_sectors + g->root_sectors;
		g->clusters = total > meta ? (total - meta) / g->spc : 0;
		uint64_t need = ((g->clusters + 2) * g->type / 8 + ss - 1) / ss;
		if (need <= g->fat_sectors)
			break;
		g->fat_sectors = need;
	}
}

static bool type_fits(const struct geometry *g)
{
	if (g->type == 12)
		return g->clusters >= 1 && g->clusters < 4085;
	if (g->type == 16)
		return g->clusters >= 4085 && g->clusters < 65525;
	return g->clusters >= 65525 && g->clusters < 0x0ffffff5;
}

static bool has_file_system(void)
{
	uint8_t buf[2048];
	if (pread(fd, buf, sizeof(buf), 0) != sizeof(buf))
		return false;
	uint16_t magic;
	memcpy(&magic, buf + 1024 + 0x38, 2);
	return magic == 0xef53 || (buf[510] == 0x55 && buf[511] == 0xaa);
}

static void usage(void)
{
	fprintf(stderr, "usage: mkfs.fat [-Iq] [-F 12|16|32] [-n label] [-s sectors-per-cluster] device\n");
	exit(2);
}

int main(int argc, char **argv)
{
	int c, type = 0;
	uint32_t spc = 0;
	bool force = false, quiet = false;
	const char *label = NULL;

	while ((c = getopt(argc, argv, "IqF:n:s:")) != -1) {
		switch (c) {
		case 'I': force = true; break;
		case 'q': quiet = true; break;
		case 'F': type = atoi(optarg); break;
		case 'n': label = optarg; break;
		case 's': spc = atoi(optarg); break;
		default: usage();
		}
	}
	if (optind != argc - 1)
		usage();
	device = argv[optind];
	if (type && type != 12 && type != 16 && type != 32)
		die("-F: 12, 16 or 32");
	if (spc && (spc > 128 || (spc & (spc - 1))))
		die("-s: a power of two up to 128");
	if (label && strlen(label) > 11)
		die("the label is at most 11 characters");

	fd = open(device, O_RDWR);
	if (fd < 0)
		die("%s: %s", device, strerror(errno));
	struct stat st;
	if (fstat(fd, &st) < 0)
		die("%s: %s", device, strerror(errno));
	/* A disk: ours alone to write while we do (not mounted, nor made twice). */
	if (S_ISBLK(st.st_mode) && (errno = -blk_claim_fd(fd)) != 0)
		die("%s: %s", device, errno == EBUSY ? "in use (mounted?)" : strerror(errno));
	if (S_ISBLK(st.st_mode) && st.st_blksize >= 512 && st.st_blksize <= 4096)
		ss = st.st_blksize;
	uint64_t total = st.st_size / ss;
	if (total > 0xffffffffu)
		total = 0xffffffffu;
	if (total < 64)
		die("%s is too small", device);
	if (!force && has_file_system())
		die("%s has a file system or partition table on it (-I to replace it)", device);

	uint64_t bytes = total * ss;
	struct geometry g = { .type = type ? type : bytes < (16u << 20) ? 12 :
						    bytes < (512u << 20) ? 16 : 32 };
	g.spc = spc ? spc : default_spc(g.type, bytes / 512);
	if (!spc && ss > 512)
		g.spc = g.spc * 512 / ss ? g.spc * 512 / ss : 1;
	compute(&g, total);
	/* Without -s, a cluster size that gives the type its count, if there is one. */
	while (!spc && !type_fits(&g) && g.type != 12 && g.clusters >= 65525 && g.spc < 128) {
		g.spc *= 2;
		compute(&g, total);
	}
	while (!spc && !type_fits(&g) && g.spc > 1 && (g.type == 32 || g.clusters < 4085)) {
		g.spc /= 2;
		compute(&g, total);
	}
	if (!type_fits(&g))
		die("FAT%d cannot have %llu clusters (%s, %u sectors a cluster)", g.type,
		    (unsigned long long)g.clusters,
		    g.type == 32 ? "too small" : g.clusters < 4085 ? "too small" : "too large", g.spc);

	/* The boot sector. */
	uint8_t *boot = calloc(1, ss);
	uint32_t serial;
	if (getrandom(&serial, 4, 0) != 4)
		die("no random numbers: %s", strerror(errno));
	boot[0] = 0xeb;
	boot[1] = g.type == 32 ? 0x58 : 0x3c;
	boot[2] = 0x90;
	memcpy(boot + 3, "INIX    ", 8);
	put16(boot + 11, ss);
	boot[13] = g.spc;
	put16(boot + 14, g.reserved);
	boot[16] = 2;
	put16(boot + 17, g.root_entries);
	if (total < 65536 && g.type != 32)
		put16(boot + 19, total);
	else
		put32(boot + 32, total);
	boot[21] = 0xf8;
	put16(boot + 24, 63);
	put16(boot + 26, 255);
	char vlabel[11];
	memset(vlabel, ' ', 11);
	if (label)
		for (size_t i = 0; i < strlen(label); i++)
			vlabel[i] = label[i] >= 'a' && label[i] <= 'z' ? label[i] - 32 : label[i];
	uint8_t *ext;                           /* the extended boot record */
	if (g.type == 32) {
		put32(boot + 36, g.fat_sectors);
		put32(boot + 44, 2);            /* the root directory's cluster */
		put16(boot + 48, 1);            /* FSInfo */
		put16(boot + 50, 6);            /* the boot sector's copy */
		ext = boot + 64;
	} else {
		put16(boot + 22, g.fat_sectors);
		ext = boot + 36;
	}
	ext[0] = 0x80;
	ext[2] = 0x29;
	put32(ext + 3, serial);
	memcpy(ext + 7, label ? vlabel : "NO NAME    ", 11);
	memcpy(ext + 18, g.type == 12 ? "FAT12   " : g.type == 16 ? "FAT16   " : "FAT32   ", 8);
	/* Not bootable: the code says so to a BIOS (int 0x18), and stops. */
	uint8_t *code = ext + 26;
	static const uint8_t stub[] = { 0xcd, 0x18, 0xf4, 0xeb, 0xfd };
	memcpy(code, stub, sizeof(stub));
	boot[510] = 0x55;
	boot[511] = 0xaa;

	/* Reserved sectors, FATs and the root directory, zeroed, then filled in. */
	uint64_t fat0 = g.reserved, root = fat0 + 2ull * g.fat_sectors;
	zero_sectors(0, root + g.root_sectors + (g.type == 32 ? g.spc : 0));
	write_at(0, boot, ss);
	if (g.type == 32) {
		uint8_t *info = calloc(1, ss);
		put32(info, 0x41615252);
		put32(info + 484, 0x61417272);
		put32(info + 488, g.clusters - 1);      /* free: all but the root */
		put32(info + 492, 3);                   /* where to look first */
		put32(info + 508, 0xaa550000);
		write_at(1, info, ss);
		write_at(6, boot, ss);
		write_at(7, info, ss);
		free(info);
	}
	uint8_t *fat = calloc(1, ss);
	if (g.type == 12) {
		fat[0] = 0xf8, fat[1] = 0xff, fat[2] = 0xff;
	} else if (g.type == 16) {
		put16(fat, 0xfff8);
		put16(fat + 2, 0xffff);
	} else {
		put32(fat, 0x0ffffff8);
		put32(fat + 4, 0x0fffffff);
		put32(fat + 8, 0x0fffffff);     /* cluster 2: the root directory */
	}
	write_at(fat0, fat, ss);
	write_at(fat0 + g.fat_sectors, fat, ss);
	if (label) {
		/* The label as the root directory's first entry, too. */
		uint8_t *dir = calloc(1, ss);
		memcpy(dir, vlabel, 11);
		dir[11] = 0x08;                 /* ATTR_VOLUME_ID */
		write_at(root, dir, ss);
		free(dir);
	}
	if (fsync(fd) < 0 && errno != EINVAL && errno != ENOSYS)
		die("%s: %s", device, strerror(errno));
	if (!quiet)
		printf("%s: FAT%d, %llu clusters of %u bytes\n", device, g.type,
		       (unsigned long long)g.clusters, g.spc * ss);
	free(boot);
	free(fat);
	return 0;
}
