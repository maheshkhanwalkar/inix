/*
 * fsck.fat: check (and with -y repair) a FAT file system.
 *
 *   fsck.fat [-n | -p | -y] [-fv] device
 *
 * It walks the directory tree from the root, following each file's and
 * directory's cluster chain: a chain must stay within the volume, not
 * run into a free cluster or another chain, and be as long as the file.
 * Then it compares the FATs, looks for clusters in use that nothing
 * reaches (lost), and checks FAT32's free count and the dirty flag.
 *
 * Repairs: a chain is cut where it goes wrong (and a file's size made to
 * fit its chain, or its chain to fit its size), lost clusters are freed,
 * the first FAT is copied to the others, and the counts are set.  Long
 * names are not checked.  The dirty flag is set again (cleanly
 * unmounted) once no errors are left; if some are, the "no errors" bit
 * is cleared, and msdosfs then mounts it read-only.
 *
 * -p (preen, at boot) repairs as -y does, but checks only a file system
 * whose dirty flag says it was not cleanly unmounted (msdosfs clears it
 * while mounted writable) or that has errors noted, or FAT12, which has
 * neither.  -f checks all the
 * same.
 *
 * Exits 0 if the file system is clean, 1 if it was repaired, 4 if
 * errors are left (as with -n), 8 if it could not be checked.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <inix/server.h>

#define ATTR_VOLUME   0x08
#define ATTR_DIR      0x10
#define ATTR_LFN      0x0f
#define MAX_DEPTH     64

static int fd;
static const char *device;
static bool repair, preen, verbose;
static int errors, fixed;

/* The volume. */
static uint32_t bps, spc, csize, reserved, nfats, root_entries, fat_sectors;
static uint64_t total_sectors, data_start, root_start, root_sectors;
static uint32_t nclusters, root_cluster;        /* clusters 2 .. nclusters + 1 */
static int type;
static uint32_t *fat;                   /* the first FAT, decoded */
static uint8_t *used;                   /* clusters reached */
static bool fat_dirty;
static long nfiles, ndirs;

static void fail(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));
static void fail(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fprintf(stderr, "fsck.fat: ");
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
	exit(8);
}

/* An error: reported, and repaired (by the caller) if -y. */
static bool problem(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static bool problem(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	if (preen)
		printf("%s: ", device);
	vprintf(fmt, ap);
	va_end(ap);
	printf(repair ? " (fixed)\n" : "\n");
	if (repair)
		fixed++;
	else
		errors++;
	return repair;
}

/* (A disk may give or take a large transfer in parts.) */
static void read_at(uint64_t off, void *buf, size_t n)
{
	for (size_t done = 0; done < n;) {
		ssize_t r = pread(fd, (char *)buf + done, n - done, off + done);
		if (r <= 0)
			fail("%s: reading at %llu: %s", device, (unsigned long long)(off + done),
			     r < 0 ? strerror(errno) : "past the end");
		done += r;
	}
}

static void write_at(uint64_t off, const void *buf, size_t n)
{
	for (size_t done = 0; done < n;) {
		ssize_t r = pwrite(fd, (const char *)buf + done, n - done, off + done);
		if (r <= 0)
			fail("%s: writing at %llu: %s", device, (unsigned long long)(off + done),
			     r < 0 ? strerror(errno) : "past the end");
		done += r;
	}
}

static uint16_t get16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t get32(const uint8_t *p) { return get16(p) | (uint32_t)get16(p + 2) << 16; }
static void put16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static void put32(uint8_t *p, uint32_t v) { put16(p, v); put16(p + 2, v >> 16); }

/* ------------------------------------------------------------ the FAT */

static uint32_t eoc(void) { return type == 12 ? 0xfff : type == 16 ? 0xffff : 0x0fffffff; }
static uint32_t eoc_min(void) { return type == 12 ? 0xff8 : type == 16 ? 0xfff8 : 0x0ffffff8; }
static uint32_t bad_mark(void) { return eoc_min() - 1; }

static void decode_fat(const uint8_t *raw, uint32_t *out)
{
	for (uint32_t c = 0; c < nclusters + 2; c++) {
		if (type == 12) {
			uint32_t v = get16(raw + c * 3 / 2);
			out[c] = c & 1 ? v >> 4 : v & 0xfff;
		} else if (type == 16) {
			out[c] = get16(raw + c * 2);
		} else {
			out[c] = get32(raw + c * 4) & 0x0fffffff;
		}
	}
}

static void encode_fat(uint8_t *raw)
{
	for (uint32_t c = 0; c < nclusters + 2; c++) {
		if (type == 12) {
			uint8_t *p = raw + c * 3 / 2;
			uint16_t v = get16(p);
			v = c & 1 ? (v & 0x000f) | fat[c] << 4 : (v & 0xf000) | fat[c];
			put16(p, v);
		} else if (type == 16) {
			put16(raw + c * 2, fat[c]);
		} else {
			/* (The top four bits are reserved: kept.) */
			put32(raw + c * 4, (get32(raw + c * 4) & 0xf0000000) | fat[c]);
		}
	}
}

static void set_fat(uint32_t c, uint32_t v)
{
	fat[c] = v;
	fat_dirty = true;
}

/* ------------------------------------------------------------ chains */

static bool in_range(uint32_t c)
{
	return c >= 2 && c < nclusters + 2;
}

static uint64_t cluster_offset(uint32_t c)
{
	return (data_start + (uint64_t)(c - 2) * spc) * bps;
}

/* Free a chain from c on (clusters not yet reached by anything else). */
static void free_chain(uint32_t c)
{
	while (in_range(c) && !used[c] && fat[c] != 0) {
		uint32_t next = fat[c];
		set_fat(c, 0);
		c = next;
	}
}

/*
 * Follow the chain from first, marking it reached; cut it where it goes
 * wrong.  want: the clusters a file needs (-1: a directory, any).
 * Returns the clusters kept; *first may become 0 (nothing kept).
 */
static bool chain_broken;               /* the last chain checked was cut */

static uint32_t check_chain(const char *path, uint32_t *first, long want)
{
	uint32_t c = *first, prev = 0, n = 0;
	chain_broken = false;
	for (;;) {
		const char *why = !in_range(c) ? "goes outside the volume" :
				  used[c] ? "is cross-linked with another file" :
				  fat[c] == 0 ? "runs into a free cluster" : NULL;
		if (why) {
			chain_broken = true;
			if (problem("%s: its chain %s at cluster %u", path, why, c)) {
				if (prev)
					set_fat(prev, eoc());
				else
					*first = 0;
			}
			break;
		}
		used[c] = 1;
		n++;
		if (want >= 0 && (long)n == want && fat[c] < eoc_min()) {
			if (problem("%s: its chain is longer than the file", path)) {
				uint32_t rest = fat[c];
				set_fat(c, eoc());
				free_chain(rest);
			}
			break;
		}
		uint32_t next = fat[c];
		if (next >= eoc_min())
			break;
		if (next == bad_mark()) {
			if (problem("%s: its chain runs into a bad cluster", path))
				set_fat(c, eoc());
			break;
		}
		prev = c;
		c = next;
	}
	return n;
}

/* ------------------------------------------------------------ directories */

static void check_dir(uint32_t cluster, uint32_t parent, const char *path, int depth);

/* A directory's contents: its clusters (0: FAT12/16's root region). */
static uint8_t *read_dir(uint32_t cluster, size_t *len, uint32_t **clusters, uint32_t *nc)
{
	if (cluster == 0) {
		*len = root_sectors * bps;
		uint8_t *buf = malloc(*len);
		read_at(root_start * bps, buf, *len);
		*nc = 0;
		*clusters = NULL;
		return buf;
	}
	/* (The chain was checked, and cut where needed, by now.) */
	uint32_t n = 0, cap = 16;
	uint32_t *list = malloc(cap * sizeof(*list));
	for (uint32_t c = cluster; in_range(c) && n < nclusters; c = fat[c]) {
		if (n == cap)
			list = realloc(list, (cap *= 2) * sizeof(*list));
		list[n++] = c;
		if (fat[c] >= eoc_min() || fat[c] == 0)
			break;
	}
	*len = (size_t)n * csize;
	uint8_t *buf = malloc(*len ? *len : 1);
	for (uint32_t i = 0; i < n; i++)
		read_at(cluster_offset(list[i]), buf + (size_t)i * csize, csize);
	*clusters = list;
	*nc = n;
	return buf;
}

static void write_dir(uint32_t cluster, const uint8_t *buf, size_t len, const uint32_t *clusters,
		      uint32_t nc)
{
	if (cluster == 0) {
		write_at(root_start * bps, buf, len);
		return;
	}
	for (uint32_t i = 0; i < nc; i++)
		write_at(cluster_offset(clusters[i]), buf + (size_t)i * csize, csize);
}

/* "NAME    EXT" as name.ext. */
static void entry_name(const uint8_t *e, char *out)
{
	int n = 0;
	for (int i = 0; i < 8 && e[i] != ' '; i++)
		out[n++] = i == 0 && e[0] == 0x05 ? (char)0xe5 : e[i];
	if (e[8] != ' ') {
		out[n++] = '.';
		for (int i = 8; i < 11 && e[i] != ' '; i++)
			out[n++] = e[i];
	}
	out[n] = '\0';
}

static uint32_t entry_cluster(const uint8_t *e)
{
	return get16(e + 26) | (type == 32 ? (uint32_t)get16(e + 20) << 16 : 0);
}

static void set_entry_cluster(uint8_t *e, uint32_t c)
{
	put16(e + 26, c);
	put16(e + 20, type == 32 ? c >> 16 : 0);
}

static void check_dir(uint32_t cluster, uint32_t parent, const char *path, int depth)
{
	size_t len;
	uint32_t *clusters, nc;
	uint8_t *buf = read_dir(cluster, &len, &clusters, &nc);
	bool changed = false;

	for (size_t at = 0; at + 32 <= len; at += 32) {
		uint8_t *e = buf + at;
		if (e[0] == 0x00)
			break;                          /* the end */
		if (e[0] == 0xe5 || e[11] == ATTR_LFN || (e[11] & ATTR_VOLUME))
			continue;
		char name[16], sub[4096];
		entry_name(e, name);
		uint32_t first = entry_cluster(e);
		bool is_dir = e[11] & ATTR_DIR;

		if (!strcmp(name, ".") || !strcmp(name, "..")) {
			uint32_t expect = !strcmp(name, ".") ? cluster : parent;
			if (type == 32 && expect == root_cluster && name[1])
				expect = 0;             /* (.. of a child of the root is 0) */
			if (cluster && first != expect &&
			    problem("%s: its '%s' points to cluster %u, not %u", path, name, first, expect)) {
				set_entry_cluster(e, expect);
				changed = true;
			}
			continue;
		}
		snprintf(sub, sizeof(sub), "%s%s%s", path, strcmp(path, "/") ? "/" : "", name);
		if (verbose)
			printf("%s\n", sub);
		if (is_dir) {
			ndirs++;
			if (first == 0) {
				if (problem("%s: a directory without clusters", sub)) {
					e[0] = 0xe5;    /* (gone) */
					changed = true;
				}
				continue;
			}
			uint32_t kept = first;
			check_chain(sub, &kept, -1);
			if (kept != first) {
				e[0] = 0xe5;
				changed = true;
				continue;
			}
			if (depth >= MAX_DEPTH) {
				problem("%s: directories nested too deeply to check", sub);
				continue;
			}
			check_dir(first, cluster ? cluster : (type == 32 ? root_cluster : 0), sub,
				  depth + 1);
			continue;
		}
		nfiles++;
		uint32_t size = get32(e + 28);
		long want = (size + (uint64_t)csize - 1) / csize;
		if (first == 0) {
			if (size && problem("%s: %u bytes, but no clusters", sub, size)) {
				put32(e + 28, 0);
				changed = true;
			}
			continue;
		}
		if (want == 0) {
			if (problem("%s: an empty file with clusters", sub)) {
				free_chain(first);
				set_entry_cluster(e, 0);
				changed = true;
			}
			continue;
		}
		uint32_t kept = first;
		uint32_t n = check_chain(sub, &kept, want);
		if (kept != first) {
			set_entry_cluster(e, kept);
			put32(e + 28, 0);
			changed = true;
		} else if ((long)n < want && !(chain_broken && !repair) &&
			   problem("%s: %u bytes, but clusters for only %llu", sub, size,
				   (unsigned long long)n * csize)) {
			put32(e + 28, n * csize);
			changed = true;
		}
	}
	if (changed && repair)
		write_dir(cluster, buf, len, clusters, nc);
	free(buf);
	free(clusters);
}

/* ------------------------------------------------------------ main */

int main(int argc, char **argv)
{
	bool force = false;
	int c;
	while ((c = getopt(argc, argv, "nyfvp")) != -1) {
		switch (c) {
		case 'n': repair = preen = false; break;
		case 'y': repair = true; preen = false; break;
		case 'p': repair = preen = true; break;
		case 'f': force = true; break;
		case 'v': verbose = true; break;
		default:
			fprintf(stderr, "usage: fsck.fat [-n | -p | -y] [-fv] device\n");
			return 8;
		}
	}
	if (optind != argc - 1) {
		fprintf(stderr, "usage: fsck.fat [-n | -p | -y] [-fv] device\n");
		return 8;
	}
	device = argv[optind];
	fd = open(device, repair ? O_RDWR : O_RDONLY);
	if (fd < 0)
		fail("%s: %s", device, strerror(errno));
	/* Repairing a disk: ours alone to write while we do (not mounted). */
	struct stat st;
	if (repair && fstat(fd, &st) == 0 && S_ISBLK(st.st_mode) &&
	    (errno = -blk_claim_fd(fd)) != 0)
		fail("%s: %s", device, errno == EBUSY ? "in use (mounted?)" : strerror(errno));

	uint8_t boot[512];
	read_at(0, boot, sizeof(boot));
	bps = get16(boot + 11);
	spc = boot[13];
	reserved = get16(boot + 14);
	nfats = boot[16];
	root_entries = get16(boot + 17);
	total_sectors = get16(boot + 19) ? get16(boot + 19) : get32(boot + 32);
	fat_sectors = get16(boot + 22) ? get16(boot + 22) : get32(boot + 36);
	if (boot[510] != 0x55 || boot[511] != 0xaa || bps < 512 || bps > 4096 || (bps & (bps - 1)) ||
	    !spc || (spc & (spc - 1)) || !reserved || !nfats || !fat_sectors || !total_sectors)
		fail("%s: not a FAT file system", device);
	csize = bps * spc;
	root_sectors = (root_entries * 32 + bps - 1) / bps;
	root_start = reserved + (uint64_t)nfats * fat_sectors;
	data_start = root_start + root_sectors;
	if (data_start >= total_sectors)
		fail("%s: its FATs and root directory fill it", device);
	nclusters = (total_sectors - data_start) / spc;
	type = nclusters < 4085 ? 12 : nclusters < 65525 ? 16 : 32;
	root_cluster = type == 32 ? get32(boot + 44) : 0;
	if ((uint64_t)(nclusters + 2) * type / 8 > (uint64_t)fat_sectors * bps)
		fail("%s: its FAT is too small for its %u clusters", device, nclusters);

	/* The FATs: the first is the one used; the others must be the same. */
	size_t fat_bytes = (size_t)fat_sectors * bps;
	uint8_t *raw = malloc(fat_bytes), *other = malloc(fat_bytes);
	fat = calloc(nclusters + 2, sizeof(*fat));
	used = calloc(nclusters + 2, 1);
	if (!raw || !other || !fat || !used)
		fail("out of memory");
	read_at((uint64_t)reserved * bps, raw, fat_bytes);
	decode_fat(raw, fat);

	/*
	 * The dirty flag: FAT[1]'s "cleanly unmounted" bit (FAT16 and
	 * FAT32); and its "no errors" bit, which a check that leaves errors
	 * clears, so that it is mounted read-only until checked again.
	 */
	uint32_t clean_bit = type == 16 ? 0x8000 : type == 32 ? 0x08000000 : 0;
	uint32_t ok_bit = type == 16 ? 0x4000 : type == 32 ? 0x04000000 : 0;
	bool clean = clean_bit && (fat[1] & clean_bit);
	bool noted = ok_bit && !(fat[1] & ok_bit);
	if (preen && clean && !noted && !force) {
		printf("%s: clean\n", device);
		return 0;
	}
	if (clean_bit && !clean)
		printf("%s: not unmounted cleanly\n", device);
	if (noted)
		printf("%s: errors were noted on it\n", device);
	bool fats_differ = false;
	for (uint32_t i = 1; i < nfats; i++) {
		read_at(((uint64_t)reserved + (uint64_t)i * fat_sectors) * bps, other, fat_bytes);
		uint32_t *decoded = calloc(nclusters + 2, sizeof(*decoded));
		decode_fat(other, decoded);
		if (memcmp(decoded + 2, fat + 2, nclusters * sizeof(*fat)))
			fats_differ = true;
		free(decoded);
	}
	if (fats_differ && problem("the FATs differ: the first is used"))
		fat_dirty = true;

	/* The tree. */
	if (type == 32) {
		uint32_t first = root_cluster;
		check_chain("/", &first, -1);
		if (first != root_cluster)
			fail("%s: the root directory's chain is broken", device);
	}
	check_dir(root_cluster, 0, "/", 0);

	/* Lost clusters: in use, but not in any chain. */
	uint32_t lost = 0, in_use = 0;
	for (uint32_t i = 2; i < nclusters + 2; i++) {
		if (fat[i] == 0 || fat[i] == bad_mark())
			continue;
		if (!used[i])
			lost++;
		else
			in_use++;
	}
	if (lost && problem("%u clusters in use by no file", lost)) {
		for (uint32_t i = 2; i < nclusters + 2; i++)
			if (fat[i] && fat[i] != bad_mark() && !used[i])
				set_fat(i, 0);
	}

	/* FAT32's FSInfo: the free count, if it keeps one. */
	if (type == 32) {
		uint16_t info_sector = get16(boot + 48);
		uint8_t *info = malloc(bps);
		read_at((uint64_t)info_sector * bps, info, bps);
		if (get32(info) == 0x41615252 && get32(info + 484) == 0x61417272) {
			uint32_t free_count = 0;
			for (uint32_t i = 2; i < nclusters + 2; i++)
				free_count += fat[i] == 0;
			uint32_t stored = get32(info + 488);
			if (stored != 0xffffffff && stored != free_count &&
			    problem("the free cluster count is %u, not %u", stored, free_count)) {
				put32(info + 488, free_count);
				write_at((uint64_t)info_sector * bps, info, bps);
			}
		}
		free(info);
	}

	if (repair && clean_bit) {
		uint32_t want = errors ? fat[1] & ~ok_bit : fat[1] | clean_bit | ok_bit;
		if (want != fat[1])
			set_fat(1, want);
	}
	if (fat_dirty && repair) {
		encode_fat(raw);
		for (uint32_t i = 0; i < nfats; i++)
			write_at(((uint64_t)reserved + (uint64_t)i * fat_sectors) * bps, raw, fat_bytes);
	}
	if (repair && (fixed || fat_dirty))
		fsync(fd);
	printf("%s: FAT%d, %ld files, %ld directories, %u/%u clusters used%s\n", device, type,
	       nfiles, ndirs, in_use, nclusters,
	       errors ? ": errors left" : fixed ? ": repaired" : "");
	return errors ? 4 : fixed ? 1 : 0;
}
