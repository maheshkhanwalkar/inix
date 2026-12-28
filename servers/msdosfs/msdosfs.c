/*
 * msdosfs: the FAT file system (FAT12, FAT16 and FAT32, with long names).
 *
 *   msdosfs [-r] blk/sd0p1
 *
 * Layout: reserved sectors (the boot sector with the BIOS parameter
 * block), then the FATs (copies of a table with one entry per cluster:
 * the next cluster of its file, 0 if free, or end of chain), then on
 * FAT12/16 the fixed root directory, then the data clusters, numbered
 * from 2.  A directory is an array of 32-byte entries: a file's long name
 * is stored in extra entries just before its 8.3 entry.
 *
 * FAT has no inodes, so a file is known by the position of its directory
 * entry.  Nodes for files in use are kept in a table by that position,
 * so all opens of a file share one node.  A directory is known by its
 * first cluster, where 0 is the root (as in ".." entries).
 *
 * Metadata (FATs, directories) goes through the block cache in sectors;
 * file data goes by bdirect_io, in runs of contiguous clusters, through
 * libfs's file data cache.
 *
 * FAT16 and FAT32 say whether they were cleanly unmounted, in a bit of
 * the second FAT entry (as Windows has it): cleared while mounted
 * writable, set again on unmount.  fsck.fat -p checks one with it clear.
 */
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <dirent.h>
#include <inix/bcache.h>
#include <inix/fs.h>
#include <inix/ipc.h>

#define ATTR_RDONLY  0x01
#define ATTR_HIDDEN  0x02
#define ATTR_SYSTEM  0x04
#define ATTR_VOLUME  0x08
#define ATTR_DIR     0x10
#define ATTR_ARCHIVE 0x20
#define ATTR_LFN     0x0f               /* RDONLY | HIDDEN | SYSTEM | VOLUME */

#define NTRES_LOWER_BASE 0x08           /* (Windows NT) show the base in lower case */
#define NTRES_LOWER_EXT  0x10

#define SLOT_FREE    0xe5               /* name[0] of a deleted entry */
#define LFN_LAST     0x40               /* in ord: the first entry stored */
#define LFN_CHARS    13
#define NAME_MAX_LEN 255
#define MAX_SECTOR   4096

struct dirent83 {
	uint8_t name[11];               /* 8.3, space padded */
	uint8_t attr, ntres, ctime_tenth;
	uint16_t ctime, cdate, adate, first_hi, mtime, mdate, first_lo;
	uint32_t size;
};
/* Every field is at its natural alignment, so no packing is needed. */
_Static_assert(sizeof(struct dirent83) == 32, "directory entries are 32 bytes");

struct lfn_entry {
	uint8_t ord;
	uint16_t name1[5];
	uint8_t attr, type, checksum;
	uint16_t name2[6];
	uint16_t first;                 /* always 0 */
	uint16_t name3[2];
} __attribute__((packed));

/* The mounted file system. */
static struct bdev dev;
static int fat_type;                    /* 12, 16 or 32 */
static unsigned bps;                    /* bytes per sector */
static unsigned spc;                    /* sectors per cluster */
static unsigned cb;                     /* bytes per cluster */
static unsigned nfats;
static uint32_t fat_start, fat_sectors;
static uint32_t root_start, root_entries;       /* FAT12/16 */
static uint32_t root_cluster;                   /* FAT32 */
static uint32_t data_start;
static uint32_t nclusters;              /* clusters 2 .. nclusters + 1 */
static uint32_t free_hint = 2;

/*
 * FAT32 keeps a free cluster count and a search hint in the FSInfo
 * sector.  The count is maintained while mounted and written on sync.
 */
static uint32_t fsinfo_sector;          /* 0: none */
static uint32_t free_count = 0xffffffff;/* 0xffffffff: unknown */
static bool fsinfo_dirty;

/* A file or directory in use. */
struct fs_node {
	struct fs_node *next;
	int refs;
	uint64_t entry;                 /* byte offset of its 8.3 entry; 0: root */
	struct dirent83 de;             /* a copy of the entry */
	bool unlinked;                  /* removed while in use: free at last put */
	uint32_t cur_index, cur_cluster;/* a position in the chain (0: none; pos_lock) */
};

/*
 * Lookups and reads may run in several threads at once (<inix/fs.h>):
 * the list of nodes and their counts are under nodes_lock, and each
 * node's remembered position in its chain under pos_lock.  The rest of
 * a node only changes in requests that run alone.
 */
static struct fs_node root_node = { .refs = 1, .de = { .attr = ATTR_DIR } };
static struct fs_node *nodes;
static pthread_mutex_t nodes_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t pos_lock = PTHREAD_MUTEX_INITIALIZER;

/* A directory entry as found by dir_next. */
struct entry {
	struct dirent83 de;
	uint64_t off;                   /* of the 8.3 entry */
	uint32_t first_slot, index;     /* its first slot (long name) and 8.3 slot */
	char name[NAME_MAX_LEN * 3 + 1];/* the long name (UTF-8) or the 8.3 one */
	char short_name[13];
};

/* ------------------------------------------------------------ helpers */

static uint32_t entry_first(const struct dirent83 *de)
{
	return (uint32_t)de->first_hi << 16 | de->first_lo;
}

static void set_entry_first(struct dirent83 *de, uint32_t c)
{
	de->first_hi = fat_type == 32 ? c >> 16 : 0;
	de->first_lo = c;
}

static uint64_t cluster_off(uint32_t c)
{
	return ((uint64_t)data_start + (uint64_t)(c - 2) * spc) * bps;
}

static void fat_set_time(time_t t, uint16_t *date, uint16_t *tm_)
{
	struct tm tm;
	gmtime_r(&t, &tm);
	if (tm.tm_year < 80)
		tm = (struct tm){ .tm_year = 80, .tm_mday = 1 };
	*date = (tm.tm_year - 80) << 9 | (tm.tm_mon + 1) << 5 | tm.tm_mday;
	*tm_ = tm.tm_hour << 11 | tm.tm_min << 5 | tm.tm_sec / 2;
}

static void fat_now(uint16_t *date, uint16_t *tm_)
{
	fat_set_time(time(NULL), date, tm_);
}

static time_t fat_time(uint16_t date, uint16_t t)
{
	if (date == 0)
		return 0;
	struct tm tm = {
		.tm_year = 80 + (date >> 9), .tm_mon = ((date >> 5) & 15) - 1, .tm_mday = date & 31,
		.tm_hour = t >> 11, .tm_min = (t >> 5) & 63, .tm_sec = (t & 31) * 2,
	};
	return timegm(&tm);
}

/* ---------------------------------------------------------------- FAT */

static uint32_t eoc_min(void)
{
	return fat_type == 12 ? 0xff8 : fat_type == 16 ? 0xfff8 : 0x0ffffff8;
}

static bool is_eoc(uint32_t v)
{
	return v >= eoc_min();
}

static bool valid_cluster(uint32_t c)
{
	return c >= 2 && c < nclusters + 2;
}

static int fat_get(uint32_t c, uint32_t *v)
{
	uint64_t base = (uint64_t)fat_start * bps;
	int r;

	if (fat_type == 12) {
		uint16_t x;
		r = bcache_io(base + c + c / 2, &x, 2, false);
		*v = c & 1 ? x >> 4 : x & 0xfff;
	} else if (fat_type == 16) {
		uint16_t x;
		r = bcache_io(base + 2 * c, &x, 2, false);
		*v = x;
	} else {
		uint32_t x;
		r = bcache_io(base + 4 * (uint64_t)c, &x, 4, false);
		*v = x & 0x0fffffff;
	}
	return r;
}

/* Set an entry in every copy of the FAT. */
static int fat_set(uint32_t c, uint32_t v)
{
	for (unsigned i = 0; i < nfats; i++) {
		uint64_t base = ((uint64_t)fat_start + (uint64_t)i * fat_sectors) * bps;
		int r;
		if (fat_type == 12) {
			uint16_t x;
			if ((r = bcache_io(base + c + c / 2, &x, 2, false)) < 0)
				return r;
			x = c & 1 ? (x & 0x000f) | (v << 4) : (x & 0xf000) | (v & 0xfff);
			r = bcache_io(base + c + c / 2, &x, 2, true);
		} else if (fat_type == 16) {
			uint16_t x = v;
			r = bcache_io(base + 2 * c, &x, 2, true);
		} else {
			uint32_t x;
			if ((r = bcache_io(base + 4 * (uint64_t)c, &x, 4, false)) < 0)
				return r;
			x = (x & 0xf0000000) | (v & 0x0fffffff);   /* the top bits are reserved */
			r = bcache_io(base + 4 * (uint64_t)c, &x, 4, true);
		}
		if (r < 0)
			return r;
	}
	return 0;
}

/* The next cluster of a chain: 0 at the end; -EIO for a broken chain. */
static int fat_next(uint32_t c, uint32_t *next)
{
	int r = fat_get(c, next);
	if (r < 0)
		return r;
	if (is_eoc(*next)) {
		*next = 0;
		return 0;
	}
	return valid_cluster(*next) ? 0 : -EIO;
}

/* Allocate a cluster at the end of a chain ('prev', or 0 for a new chain). */
static int cluster_alloc(uint32_t prev, uint32_t *out)
{
	for (uint32_t i = 0; i < nclusters; i++) {
		uint32_t c = 2 + (free_hint - 2 + i) % nclusters, v;
		int r = fat_get(c, &v);
		if (r < 0)
			return r;
		if (v != 0)
			continue;
		if ((r = fat_set(c, 0x0fffffff)) < 0 || (prev && (r = fat_set(prev, c)) < 0))
			return r;
		free_hint = c + 1 < nclusters + 2 ? c + 1 : 2;
		if (free_count != 0xffffffff)
			free_count--;
		fsinfo_dirty = true;
		*out = c;
		return 0;
	}
	return -ENOSPC;
}

static int chain_free(uint32_t c)
{
	while (c) {
		uint32_t next;
		int r = fat_next(c, &next);
		if (r < 0)
			return r;
		if ((r = fat_set(c, 0)) < 0)
			return r;
		if (free_count != 0xffffffff)
			free_count++;
		fsinfo_dirty = true;
		c = next;
	}
	return 0;
}

/* Fill a cluster (a new directory's) with zeros through the cache. */
static int cluster_zero(uint32_t c)
{
	uint64_t first = cluster_off(c) / bps;
	int err = -EIO;
	for (unsigned i = 0; i < spc; i++) {
		struct buf *b = bget(first + i, &err);
		if (!b)
			return err;
		bdirty(b);
		brelse(b);
	}
	return 0;
}

/* ------------------------------------------------------------- names */

static uint8_t lfn_checksum(const uint8_t name[11])
{
	uint8_t sum = 0;
	for (int i = 0; i < 11; i++)
		sum = ((sum & 1) << 7) + (sum >> 1) + name[i];
	return sum;
}

/* "NAME    EXT" -> "NAME.EXT", in lower case where the entry says so. */
static void short_to_str(const struct dirent83 *de, char *out)
{
	int n = 0;
	for (int i = 0; i < 8 && de->name[i] != ' '; i++) {
		char c = i == 0 && de->name[0] == 0x05 ? (char)0xe5 : (char)de->name[i];
		out[n++] = de->ntres & NTRES_LOWER_BASE && c >= 'A' && c <= 'Z' ? c + 32 : c;
	}
	if (de->name[8] != ' ') {
		out[n++] = '.';
		for (int i = 8; i < 11 && de->name[i] != ' '; i++) {
			char c = de->name[i];
			out[n++] = de->ntres & NTRES_LOWER_EXT && c >= 'A' && c <= 'Z' ? c + 32 : c;
		}
	}
	out[n] = '\0';
}

/* UTF-16 (one long name) to UTF-8. */
static void utf16_to_utf8(const uint16_t *in, int n, char *out)
{
	char *p = out;
	for (int i = 0; i < n && in[i] && in[i] != 0xffff; i++) {
		uint32_t c = in[i];
		if (c >= 0xd800 && c < 0xdc00 && i + 1 < n && in[i + 1] >= 0xdc00 && in[i + 1] < 0xe000) {
			c = 0x10000 + ((c - 0xd800) << 10) + (in[i + 1] - 0xdc00);
			i++;
		}
		if (c < 0x80) {
			*p++ = c;
		} else if (c < 0x800) {
			*p++ = 0xc0 | c >> 6;
			*p++ = 0x80 | (c & 0x3f);
		} else if (c < 0x10000) {
			*p++ = 0xe0 | c >> 12;
			*p++ = 0x80 | ((c >> 6) & 0x3f);
			*p++ = 0x80 | (c & 0x3f);
		} else {
			*p++ = 0xf0 | c >> 18;
			*p++ = 0x80 | ((c >> 12) & 0x3f);
			*p++ = 0x80 | ((c >> 6) & 0x3f);
			*p++ = 0x80 | (c & 0x3f);
		}
	}
	*p = '\0';
}

/* UTF-8 to UTF-16; returns the length in units, or -1 if too long or invalid. */
static int utf8_to_utf16(const char *in, size_t len, uint16_t *out, int max)
{
	int n = 0;
	for (size_t i = 0; i < len;) {
		uint8_t b = in[i];
		uint32_t c;
		int extra = b < 0x80 ? 0 : (b & 0xe0) == 0xc0 ? 1 : (b & 0xf0) == 0xe0 ? 2 :
			    (b & 0xf8) == 0xf0 ? 3 : -1;
		if (extra < 0 || i + extra >= len + (extra == 0))
			return -1;
		c = extra ? b & (0x3f >> extra) : b;
		for (int k = 1; k <= extra; k++) {
			if ((in[i + k] & 0xc0) != 0x80)
				return -1;
			c = c << 6 | (in[i + k] & 0x3f);
		}
		i += extra + 1;
		if (c >= 0x10000) {
			if (n + 2 > max)
				return -1;
			c -= 0x10000;
			out[n++] = 0xd800 + (c >> 10);
			out[n++] = 0xdc00 + (c & 0x3ff);
		} else {
			if (n + 1 > max)
				return -1;
			out[n++] = c;
		}
	}
	return n;
}

static bool valid_name(const char *name, size_t len)
{
	if (len == 0 || len > NAME_MAX_LEN || (len == 1 && name[0] == '.') ||
	    (len == 2 && name[0] == '.' && name[1] == '.'))
		return false;
	for (size_t i = 0; i < len; i++)
		if ((uint8_t)name[i] < 0x20 || strchr("\"*/:<>?\\|", name[i]))
			return false;
	return true;
}

static bool short_char(char c)
{
	return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
	       (c && strchr("$%'-_@~`!(){}^#&", c)) || (uint8_t)c >= 0x80;
}

/*
 * Try to store a name as 8.3 alone: it must fit and be all upper case or
 * all lower case in each part (lower case is flagged in ntres).
 */
static bool make_short(const char *name, size_t len, uint8_t out[11], uint8_t *ntres)
{
	const char *dot = memchr(name, '.', len);
	size_t blen = dot ? (size_t)(dot - name) : len, elen = dot ? len - blen - 1 : 0;
	if (blen == 0 || blen > 8 || elen > 3 || (dot && (elen == 0 || memchr(dot + 1, '.', elen))))
		return false;
	memset(out, ' ', 11);
	*ntres = 0;
	for (int part = 0; part < 2; part++) {
		const char *s = part ? dot + 1 : name;
		size_t n = part ? elen : blen;
		bool upper = false, lower = false;
		for (size_t i = 0; i < n; i++) {
			char c = s[i];
			if (c >= 'a' && c <= 'z') {
				lower = true;
				c -= 32;
			} else if (c >= 'A' && c <= 'Z') {
				upper = true;
			}
			if (!short_char(c))
				return false;
			out[(part ? 8 : 0) + i] = c;
		}
		if (upper && lower)
			return false;
		if (lower)
			*ntres |= part ? NTRES_LOWER_EXT : NTRES_LOWER_BASE;
	}
	if (out[0] == 0xe5)
		out[0] = 0x05;
	return true;
}

/* The 8.3 alias of a long name, with "~n" in it. */
static void make_alias(const char *name, size_t len, unsigned n, uint8_t out[11])
{
	const char *dot = NULL;
	for (size_t i = len; i > 0; i--) {
		if (name[i - 1] == '.') {
			dot = name + i - 1;
			break;
		}
	}
	char tail[8];
	int tlen = snprintf(tail, sizeof(tail), "~%u", n);
	int maxbase = 8 - tlen, b = 0;

	memset(out, ' ', 11);
	for (const char *p = name; p < (dot ? dot : name + len) && b < maxbase; p++) {
		char c = *p >= 'a' && *p <= 'z' ? *p - 32 : *p;
		if (c == ' ' || c == '.')
			continue;
		out[b++] = short_char(c) ? c : '_';
	}
	if (b == 0)
		out[b++] = '_';
	memcpy(out + b, tail, tlen);
	if (dot) {
		int e = 0;
		for (const char *p = dot + 1; p < name + len && e < 3; p++) {
			char c = *p >= 'a' && *p <= 'z' ? *p - 32 : *p;
			if (c == ' ')
				continue;
			out[8 + e++] = short_char(c) ? c : '_';
		}
	}
}

/* -------------------------------------------------------- directories */

/* A position in a directory; dir is its first cluster, 0 for the root. */
struct dir_iter {
	uint32_t dir;
	uint32_t index;                 /* entry */
	uint32_t cluster, cluster_index;/* where the last lookup ended */
};

static bool fixed_root(uint32_t dir)
{
	return dir == 0 && fat_type != 32;
}

/* The device offset of entry it->index in *off, or 0 past the end. */
static int dir_entry_off(struct dir_iter *it, uint64_t *off)
{
	if (fixed_root(it->dir)) {
		*off = it->index < root_entries ? (uint64_t)root_start * bps + 32ull * it->index : 0;
		return 0;
	}
	uint32_t epc = cb / 32, want = it->index / epc;
	if (!it->cluster || want < it->cluster_index) {
		it->cluster = it->dir ? it->dir : root_cluster;
		it->cluster_index = 0;
	}
	while (it->cluster_index < want) {
		uint32_t next;
		int r = fat_next(it->cluster, &next);
		if (r < 0)
			return r;
		if (!next) {
			*off = 0;
			return 0;
		}
		it->cluster = next;
		it->cluster_index++;
	}
	*off = cluster_off(it->cluster) + 32ull * (it->index % epc);
	return 0;
}

/*
 * The next entry from it->index on, skipping free slots and volume
 * labels and gathering long names.  Returns 1, 0 at the end, or -errno.
 */
static int dir_next(struct dir_iter *it, struct entry *e)
{
	uint16_t lfn[20 * LFN_CHARS];
	int expect = 0;                 /* the long name entry expected next */
	uint8_t sum = 0;
	uint32_t lfn_start = 0;

	for (;;) {
		uint64_t off;
		uint8_t raw[32];
		int r = dir_entry_off(it, &off);
		if (r < 0)
			return r;
		if (!off || (r = bcache_io(off, raw, 32, false)) < 0)
			return r < 0 ? r : 0;
		if (raw[0] == 0)
			return 0;               /* nothing in use after this */
		uint32_t index = it->index++;
		if (raw[0] == SLOT_FREE) {
			expect = 0;
			continue;
		}
		if ((raw[11] & 0x3f) == ATTR_LFN) {
			const struct lfn_entry *l = (const struct lfn_entry *)raw;
			int ord = l->ord & 0x1f;
			if (l->ord & LFN_LAST) {
				if (ord == 0 || ord > 20) {
					expect = 0;
					continue;
				}
				expect = ord;
				sum = l->checksum;
				lfn_start = index;
				memset(lfn, 0, sizeof(lfn));
			}
			if (expect == 0 || ord != expect || l->checksum != sum) {
				expect = 0;
				continue;
			}
			uint16_t *p = lfn + (ord - 1) * LFN_CHARS;
			memcpy(p, l->name1, sizeof(l->name1));
			memcpy(p + 5, l->name2, sizeof(l->name2));
			memcpy(p + 11, l->name3, sizeof(l->name3));
			expect--;
			if (expect == 0)
				expect = -1;    /* complete: the 8.3 entry comes next */
			continue;
		}
		memcpy(&e->de, raw, 32);
		if (e->de.attr & ATTR_VOLUME) {
			expect = 0;
			continue;
		}
		e->off = off;
		e->index = index;
		short_to_str(&e->de, e->short_name);
		if (expect == -1 && lfn_checksum(e->de.name) == sum) {
			utf16_to_utf8(lfn, 20 * LFN_CHARS, e->name);
			e->first_slot = lfn_start;
		} else {
			strcpy(e->name, e->short_name);
			e->first_slot = index;
		}
		return 1;
	}
}

static int dir_find(uint32_t dir, const char *name, size_t len, struct entry *e)
{
	struct dir_iter it = { .dir = dir };
	int r;
	while ((r = dir_next(&it, e)) > 0) {
		if ((strlen(e->name) == len && strncasecmp(e->name, name, len) == 0) ||
		    (strlen(e->short_name) == len && strncasecmp(e->short_name, name, len) == 0))
			return 0;
	}
	return r < 0 ? r : -ENOENT;
}

/* Is there an entry with this 8.3 name? */
static int short_exists(uint32_t dir, const uint8_t name[11])
{
	struct dir_iter it = { .dir = dir };
	struct entry *e = malloc(sizeof(*e));
	int r;
	if (!e)
		return -ENOMEM;
	while ((r = dir_next(&it, e)) > 0)
		if (memcmp(e->de.name, name, 11) == 0)
			break;
	free(e);
	return r;
}

/* Directory of a node: its first cluster (0 for the root). */
static uint32_t node_dir(const struct fs_node *n)
{
	return n == &root_node ? 0 : entry_first(&n->de);
}

/*
 * Resolve a path.  Returns 0 with its entry in *e (and its directory in
 * *parent), 1 for the root, or -errno.
 */
static int resolve(const char *path, struct entry *e, uint32_t *parent)
{
	bool root = true;
	uint32_t dir = 0;

	while (*path) {
		size_t len = strcspn(path, "/");
		if (len == 0) {
			path++;
			continue;
		}
		if (!root) {
			if (!(e->de.attr & ATTR_DIR))
				return -ENOTDIR;
			dir = entry_first(&e->de);
		}
		int r = dir_find(dir, path, len, e);
		if (r < 0)
			return r;
		if (parent)
			*parent = dir;
		root = false;
		path += len;
	}
	return root ? 1 : 0;
}

/* Split "a/b/c" into the directory "a/b" (resolved) and the name "c". */
static int resolve_parent(const char *path, uint32_t *dir, const char **name, size_t *len)
{
	const char *slash = strrchr(path, '/');
	*name = slash ? slash + 1 : path;
	*len = strlen(*name);
	if (!slash) {
		*dir = 0;
		return 0;
	}
	char *dpath = strndup(path, slash - path);
	struct entry *e = malloc(sizeof(*e));
	int r = dpath && e ? resolve(dpath, e, NULL) : -ENOMEM;
	if (r == 0 && !(e->de.attr & ATTR_DIR))
		r = -ENOTDIR;
	else if (r >= 0)
		*dir = r == 1 ? 0 : entry_first(&e->de);
	free(dpath);
	free(e);
	return r < 0 ? r : 0;
}

/*
 * Add an entry named 'name' to a directory, with the rest of it from
 * *de.  Returns the offset of the 8.3 entry in *off.
 */
static int dir_add(uint32_t dir, const char *name, size_t len, struct dirent83 *de,
		   uint64_t *off)
{
	uint16_t name16[NAME_MAX_LEN + 1];
	int nlfn = 0, r;

	if (!make_short(name, len, de->name, &de->ntres)) {
		int n16 = utf8_to_utf16(name, len, name16, NAME_MAX_LEN);
		if (n16 <= 0)
			return -EINVAL;
		nlfn = (n16 + LFN_CHARS - 1) / LFN_CHARS;
		if (n16 % LFN_CHARS) {
			name16[n16] = 0;        /* terminated, then padded with 0xffff */
			for (int i = n16 + 1; i < nlfn * LFN_CHARS; i++)
				name16[i] = 0xffff;
		}
		de->ntres = 0;
		for (unsigned n = 1;; n++) {
			if (n > 999999)
				return -EEXIST;
			make_alias(name, len, n, de->name);
			if ((r = short_exists(dir, de->name)) < 0)
				return r;
			if (r == 0)
				break;
		}
	}

	/* Find nlfn + 1 consecutive free slots, growing the directory if needed. */
	struct dir_iter it = { .dir = dir };
	uint32_t start = 0, run = 0;
	for (;; it.index++) {
		uint64_t o;
		uint8_t first;
		if ((r = dir_entry_off(&it, &o)) < 0)
			return r;
		if (!o) {
			uint32_t c;
			if (fixed_root(dir))
				return -ENOSPC;
			if ((r = cluster_alloc(it.cluster, &c)) < 0 || (r = cluster_zero(c)) < 0)
				return r;
			it.index--;
			continue;
		}
		if ((r = bcache_io(o, &first, 1, false)) < 0)
			return r;
		if (first == 0 || first == SLOT_FREE) {
			if (run++ == 0)
				start = it.index;
			if (run == (uint32_t)nlfn + 1)
				break;
		} else {
			run = 0;
		}
	}

	/* Long name entries, last part first, then the 8.3 entry. */
	uint8_t sum = lfn_checksum(de->name);
	for (int i = 0; i <= nlfn; i++) {
		struct dir_iter at = { .dir = dir, .index = start + i };
		uint64_t o;
		if ((r = dir_entry_off(&at, &o)) < 0)
			return r;
		if (i == nlfn) {
			*off = o;
			return bcache_io(o, de, 32, true);
		}
		int ord = nlfn - i;
		const uint16_t *p = name16 + (ord - 1) * LFN_CHARS;
		struct lfn_entry l = {
			.ord = ord | (i == 0 ? LFN_LAST : 0), .attr = ATTR_LFN, .checksum = sum,
		};
		memcpy(l.name1, p, sizeof(l.name1));
		memcpy(l.name2, p + 5, sizeof(l.name2));
		memcpy(l.name3, p + 11, sizeof(l.name3));
		if ((r = bcache_io(o, &l, 32, true)) < 0)
			return r;
	}
	return 0;
}

/* Mark the slots of an entry free. */
static int dir_remove(uint32_t dir, const struct entry *e)
{
	struct dir_iter it = { .dir = dir };
	uint8_t freed = SLOT_FREE;
	for (it.index = e->first_slot; it.index <= e->index; it.index++) {
		uint64_t o;
		int r = dir_entry_off(&it, &o);
		if (r < 0 || (r = bcache_io(o, &freed, 1, true)) < 0)
			return r;
	}
	return 0;
}

static int dir_empty(uint32_t dir)
{
	struct dir_iter it = { .dir = dir };
	struct entry *e = malloc(sizeof(*e));
	int r;
	if (!e)
		return -ENOMEM;
	while ((r = dir_next(&it, e)) > 0)
		if (strcmp(e->name, ".") != 0 && strcmp(e->name, "..") != 0)
			break;
	free(e);
	return r < 0 ? r : r == 0;
}

/* -------------------------------------------------------------- nodes */

/* (nodes_lock held) */
static struct fs_node *node_find(uint64_t entry)
{
	for (struct fs_node *n = nodes; n; n = n->next)
		if (n->entry == entry && !n->unlinked)
			return n;
	return NULL;
}

static struct fs_node *node_get(const struct entry *e)
{
	pthread_mutex_lock(&nodes_lock);
	struct fs_node *n = node_find(e->off);
	if (n) {
		n->refs++;
	} else if ((n = calloc(1, sizeof(*n)))) {
		n->refs = 1;
		n->entry = e->off;
		n->de = e->de;
		n->next = nodes;
		nodes = n;
	}
	pthread_mutex_unlock(&nodes_lock);
	return n;
}

/* Write the node's copy of its entry back. */
static int node_update(struct fs_node *n)
{
	if (n == &root_node || n->unlinked)
		return 0;
	return bcache_io(n->entry, &n->de, 32, true);
}

/* Free a removed file's clusters now, or when its last user is done. */
static int release_entry(const struct entry *e)
{
	pthread_mutex_lock(&nodes_lock);
	struct fs_node *n = node_find(e->off);
	if (n)
		n->unlinked = true;
	pthread_mutex_unlock(&nodes_lock);
	return n ? 0 : chain_free(entry_first(&e->de));
}

/*
 * The idx-th cluster of a file; with 'alloc', the chain is extended to
 * reach it.  Remembers the position, so walking forward is cheap.
 */
static int file_cluster(struct fs_node *n, uint32_t idx, bool alloc, uint32_t *out)
{
	uint32_t c, i;
	int r;

	if (entry_first(&n->de) == 0) {
		if (!alloc)
			return -EIO;
		if ((r = cluster_alloc(0, &c)) < 0)
			return r;
		set_entry_first(&n->de, c);
		pthread_mutex_lock(&pos_lock);
		n->cur_cluster = 0;
		pthread_mutex_unlock(&pos_lock);
	}
	pthread_mutex_lock(&pos_lock);
	i = n->cur_index;
	c = n->cur_cluster;
	pthread_mutex_unlock(&pos_lock);
	if (!c || i > idx) {
		i = 0;
		c = entry_first(&n->de);
	}
	while (i < idx) {
		uint32_t next;
		if ((r = fat_next(c, &next)) < 0)
			return r;
		if (!next) {
			if (!alloc)
				return -EIO;
			if ((r = cluster_alloc(c, &next)) < 0)
				return r;
		}
		c = next;
		i++;
	}
	pthread_mutex_lock(&pos_lock);
	n->cur_index = i;
	n->cur_cluster = c;
	pthread_mutex_unlock(&pos_lock);
	*out = c;
	return 0;
}

/* Transfer file data, in runs of contiguous clusters. */
static int file_io(struct fs_node *n, uint64_t off, char *buf, size_t len, bool write)
{
	size_t done = 0;
	int r;

	while (done < len) {
		uint32_t idx = (off + done) / cb, c;
		unsigned in = (off + done) % cb;
		if ((r = file_cluster(n, idx, write, &c)) < 0)
			return r;
		size_t run = cb - in < len - done ? cb - in : len - done;
		for (uint32_t k = 1; done + run < len; k++) {
			uint32_t next;
			if ((r = file_cluster(n, idx + k, write, &next)) < 0)
				return r;
			if (next != c + k)
				break;
			run += cb < len - done - run ? cb : len - done - run;
		}
		if ((r = bdirect_io(cluster_off(c) + in, buf + done, run, write)) < 0)
			return r;
		done += run;
	}
	return 0;
}

/* ---------------------------------------------------------- operations */

static int m_lookup(const char *path, struct fs_node **np)
{
	struct entry *e = malloc(sizeof(*e));
	if (!e)
		return -ENOMEM;
	int r = resolve(path, e, NULL);
	if (r == 1) {
		*np = &root_node;       /* (never freed: not counted) */
		r = 0;
	} else if (r == 0) {
		*np = node_get(e);
		r = *np ? 0 : -ENOMEM;
	}
	free(e);
	return r;
}

/*
 * The last user of a file removed while in use frees its clusters: an
 * open file being closed, or the removal itself, which run alone.
 */
static void m_put(struct fs_node *n)
{
	if (n == &root_node)
		return;
	pthread_mutex_lock(&nodes_lock);
	bool last = --n->refs == 0;
	if (last) {
		for (struct fs_node **p = &nodes; *p; p = &(*p)->next) {
			if (*p == n) {
				*p = n->next;
				break;
			}
		}
	}
	pthread_mutex_unlock(&nodes_lock);
	if (!last)
		return;
	if (n->unlinked)
		chain_free(entry_first(&n->de));
	free(n);
}

/* Everything is root's; the read-only attribute clears the write bits. */
static int m_stat(struct fs_node *n, struct stat *st)
{
	const struct dirent83 *de = &n->de;
	bool dir = de->attr & ATTR_DIR;
	*st = (struct stat){
		.st_ino = n == &root_node ? 1 : n->entry / 32,
		.st_mode = dir ? S_IFDIR | 0755 : S_IFREG | (de->attr & ATTR_RDONLY ? 0444 : 0644),
		.st_nlink = 1,
		.st_size = dir ? 0 : de->size,
		.st_blksize = cb,
		.st_blocks = (de->size + 511) / 512,
		.st_atime = fat_time(de->adate, 0),
		.st_mtime = fat_time(de->mdate, de->mtime),
		.st_ctime = fat_time(de->cdate, de->ctime),
	};
	return 0;
}

static ssize_t m_read(struct fs_node *n, off_t off, void *buf, size_t len)
{
	if (n->de.attr & ATTR_DIR)
		return -EISDIR;
	if (off < 0 || (uint64_t)off >= n->de.size)
		return 0;
	if (len > n->de.size - (uint64_t)off)
		len = n->de.size - (uint64_t)off;
	int r = file_io(n, off, buf, len, false);
	return r < 0 ? r : (ssize_t)len;
}

static int m_readdir(struct fs_node *n, uint64_t *cookie, struct fs_dirbuf *b)
{
	if (!(n->de.attr & ATTR_DIR))
		return -ENOTDIR;
	if (n->unlinked)
		return 0;
	struct dir_iter it = { .dir = node_dir(n), .index = *cookie };
	struct entry *e = malloc(sizeof(*e));
	int r;
	if (!e)
		return -ENOMEM;
	while ((r = dir_next(&it, e)) > 0) {
		if (strcmp(e->name, ".") == 0 || strcmp(e->name, "..") == 0)
			continue;
		if (!fs_dirbuf_add(b, e->off / 32, e->de.attr & ATTR_DIR ? DT_DIR : DT_REG,
				   e->name, strlen(e->name))) {
			it.index = e->first_slot;       /* resume with this one */
			break;
		}
	}
	*cookie = it.index;
	free(e);
	return r < 0 ? r : 0;
}

static ssize_t m_write(struct fs_node *n, off_t off, const void *buf, size_t len)
{
	static const char zeros[4096];
	int r;

	if (n->de.attr & ATTR_DIR)
		return -EISDIR;
	if (off < 0 || (uint64_t)off + len > 0xffffffffull)
		return -EFBIG;
	/* Writing past the end: the gap reads as zeros. */
	while ((uint64_t)n->de.size < (uint64_t)off) {
		uint64_t want = (uint64_t)off - n->de.size;
		size_t gap = want < sizeof(zeros) ? want : sizeof(zeros);
		if ((r = file_io(n, n->de.size, (char *)zeros, gap, true)) < 0)
			return r;
		n->de.size += gap;
	}
	if (len && (r = file_io(n, off, (char *)buf, len, true)) < 0)
		return r;
	if ((uint64_t)off + len > n->de.size)
		n->de.size = off + len;
	fat_now(&n->de.mdate, &n->de.mtime);
	n->de.adate = n->de.mdate;
	n->de.attr |= ATTR_ARCHIVE;
	return (r = node_update(n)) < 0 ? r : (ssize_t)len;
}

static int m_truncate(struct fs_node *n, off_t len)
{
	int r;
	if (n->de.attr & ATTR_DIR)
		return -EISDIR;
	if (len < 0 || len > 0xffffffffll)
		return -EFBIG;
	if (len > n->de.size)
		return (r = m_write(n, len, NULL, 0)) < 0 ? r : 0;

	uint32_t keep = (len + cb - 1) / cb, first = entry_first(&n->de);
	if (keep == 0) {
		set_entry_first(&n->de, 0);
		if (first && (r = chain_free(first)) < 0)
			return r;
	} else if (first) {
		uint32_t last, next;
		if ((r = file_cluster(n, keep - 1, false, &last)) < 0 ||
		    (r = fat_next(last, &next)) < 0)
			return r;
		if (next && ((r = fat_set(last, 0x0fffffff)) < 0 || (r = chain_free(next)) < 0))
			return r;
	}
	pthread_mutex_lock(&pos_lock);
	n->cur_cluster = 0;
	pthread_mutex_unlock(&pos_lock);
	n->de.size = len;
	fat_now(&n->de.mdate, &n->de.mtime);
	return node_update(n);
}

static struct dirent83 new_entry(uint8_t attr, uint32_t first)
{
	struct dirent83 de = { .attr = attr };
	fat_now(&de.cdate, &de.ctime);
	de.mdate = de.adate = de.cdate;
	de.mtime = de.ctime;
	set_entry_first(&de, first);
	return de;
}

/* FAT keeps the modification time, and the access date only. */
static int m_utimes(struct fs_node *n, time_t atime, time_t mtime)
{
	uint16_t unused;
	fat_set_time(mtime, &n->de.mdate, &n->de.mtime);
	fat_set_time(atime, &n->de.adate, &unused);
	return node_update(n);
}

/* FAT has no owners: everything belongs to root (see m_stat). */
static int m_create(const char *path, mode_t mode, uid_t uid, gid_t gid, struct fs_node **np)
{
	uint32_t dir;
	const char *name;
	size_t len;
	int r = resolve_parent(path, &dir, &name, &len);
	if (r < 0)
		return r;
	if (!valid_name(name, len))
		return -EINVAL;

	struct entry *e = malloc(sizeof(*e));
	if (!e)
		return -ENOMEM;
	e->de = new_entry(ATTR_ARCHIVE | (mode & 0200 ? 0 : ATTR_RDONLY), 0);
	if ((r = dir_add(dir, name, len, &e->de, &e->off)) == 0)
		r = (*np = node_get(e)) ? 0 : -ENOMEM;
	free(e);
	return r;
}

static int m_mkdir(const char *path, mode_t mode, uid_t uid, gid_t gid)
{
	uint32_t dir, c;
	const char *name;
	size_t len;
	struct entry *e = malloc(sizeof(*e));
	int r = e ? resolve(path, e, NULL) : -ENOMEM;

	free(e);
	if (r != -ENOENT)
		return r < 0 ? r : -EEXIST;
	if ((r = resolve_parent(path, &dir, &name, &len)) < 0)
		return r;
	if (!valid_name(name, len))
		return -EINVAL;
	(void)mode;

	/* The new directory's first cluster, with "." and "..". */
	if ((r = cluster_alloc(0, &c)) < 0)
		return r;
	if ((r = cluster_zero(c)) < 0)
		goto fail;
	struct dirent83 dot = new_entry(ATTR_DIR, c), dotdot = new_entry(ATTR_DIR, dir);
	memcpy(dot.name, ".          ", 11);
	memcpy(dotdot.name, "..         ", 11);
	if ((r = bcache_io(cluster_off(c), &dot, 32, true)) < 0 ||
	    (r = bcache_io(cluster_off(c) + 32, &dotdot, 32, true)) < 0)
		goto fail;

	struct dirent83 de = new_entry(ATTR_DIR, c);
	uint64_t off;
	if ((r = dir_add(dir, name, len, &de, &off)) == 0)
		return 0;
fail:
	chain_free(c);
	return r;
}

static int remove_path(const char *path, bool want_dir)
{
	struct entry *e = malloc(sizeof(*e));
	uint32_t parent;
	int r = e ? resolve(path, e, &parent) : -ENOMEM;

	if (r == 1)
		r = -EBUSY;                     /* the root */
	else if (r == 0 && want_dir && !(e->de.attr & ATTR_DIR))
		r = -ENOTDIR;
	else if (r == 0 && !want_dir && (e->de.attr & ATTR_DIR))
		r = -EISDIR;
	else if (r == 0 && want_dir && (r = dir_empty(entry_first(&e->de))) >= 0)
		r = r ? 0 : -ENOTEMPTY;
	if (r == 0 && (r = dir_remove(parent, e)) == 0)
		r = release_entry(e);
	free(e);
	return r;
}

static int m_unlink(const char *path)
{
	return remove_path(path, false);
}

static int m_rmdir(const char *path)
{
	return remove_path(path, true);
}

static int m_rename(const char *from, const char *to)
{
	struct entry *src = malloc(sizeof(*src)), *dst = malloc(sizeof(*dst));
	uint32_t sdir, ddir, dparent;
	const char *name;
	size_t len, flen = strlen(from);
	int r;

	if (!src || !dst) {
		r = -ENOMEM;
		goto out;
	}
	if ((r = resolve(from, src, &sdir)) != 0) {
		r = r == 1 ? -EBUSY : r;
		goto out;
	}
	bool is_dir = src->de.attr & ATTR_DIR;
	/* A directory cannot move into itself. */
	if (is_dir && strncmp(to, from, flen) == 0 && (to[flen] == '/' || to[flen] == '\0')) {
		r = strcmp(to, from) == 0 ? 0 : -EINVAL;
		goto out;
	}
	if ((r = resolve_parent(to, &ddir, &name, &len)) < 0)
		goto out;
	if (!valid_name(name, len)) {
		r = -EINVAL;
		goto out;
	}

	/* Replace an existing target. */
	r = resolve(to, dst, &dparent);
	if (r == 0 && dst->off != src->off) {
		bool dst_dir = dst->de.attr & ATTR_DIR;
		if (is_dir != dst_dir) {
			r = is_dir ? -ENOTDIR : -EISDIR;
			goto out;
		}
		if (dst_dir && (r = dir_empty(entry_first(&dst->de))) <= 0) {
			r = r < 0 ? r : -ENOTEMPTY;
			goto out;
		}
		if ((r = dir_remove(dparent, dst)) < 0 || (r = release_entry(dst)) < 0)
			goto out;
	} else if (r < 0 && r != -ENOENT) {
		goto out;
	}

	/* The new entry first, so that a failure leaves the old one. */
	struct dirent83 de = src->de;
	uint64_t off;
	if ((r = dir_add(ddir, name, len, &de, &off)) < 0)
		goto out;
	if ((r = dir_remove(sdir, src)) < 0)
		goto out;
	struct fs_node *n = node_find(src->off);
	if (n)
		n->entry = off;
	/* A directory that moved gets a new "..". */
	if (is_dir && sdir != ddir) {
		uint64_t o = cluster_off(entry_first(&de)) + 32;
		struct dirent83 dotdot;
		if ((r = bcache_io(o, &dotdot, 32, false)) == 0) {
			set_entry_first(&dotdot, ddir);
			r = bcache_io(o, &dotdot, 32, true);
		}
	}
out:
	free(src);
	free(dst);
	return r;
}

/* FSInfo: lead signature at 0, structure signature at 484, then count, hint. */
static int fsinfo_write(void)
{
	uint64_t off = (uint64_t)fsinfo_sector * bps;
	uint32_t sig[2], vals[2] = { free_count, free_hint };
	int r;

	if (!fsinfo_sector || !fsinfo_dirty)
		return 0;
	if ((r = bcache_io(off, &sig[0], 4, false)) < 0 ||
	    (r = bcache_io(off + 484, &sig[1], 4, false)) < 0)
		return r;
	if (sig[0] != 0x41615252 || sig[1] != 0x61417272)
		return 0;
	if ((r = bcache_io(off + 488, vals, 8, true)) == 0)
		fsinfo_dirty = false;
	return r;
}

static int m_sync(void)
{
	int r = fsinfo_write();
	return r < 0 ? r : bflush();
}

/* FAT[1]'s "cleanly unmounted" bit, set or cleared (FAT12 has none). */
static int set_clean(bool clean)
{
	uint32_t bit = fat_type == 16 ? 0x8000 : fat_type == 32 ? 0x08000000 : 0, v;
	int r;

	if (!bit)
		return 0;
	if ((r = fat_get(1, &v)) < 0)
		return r;
	uint32_t want = clean ? v | bit : v & ~bit;
	return want == v ? 0 : fat_set(1, want);
}

/*
 * Are errors noted on it?  FAT[1]'s "no errors" bit is clear: a check
 * (fsck.fat) left some.  It is then read-only until checked again.
 */
static bool errors_noted(void)
{
	uint32_t bit = fat_type == 16 ? 0x4000 : fat_type == 32 ? 0x04000000 : 0, v;
	return bit && fat_get(1, &v) == 0 && !(v & bit);
}

static int m_unmount(void)
{
	return set_clean(true);
}

/* Writable from now on: not clean until unmounted, on the disk before anything else is. */
static int make_writable(void)
{
	int r;
	if ((r = set_clean(false)) < 0 || (r = bflush()) < 0 || (r = bdev_sync(&dev)) < 0)
		return r;
	return 0;
}

static struct fs_ops msdosfs_ops, writable_ops;

/* mount -u: mounted read-only, made writable in place. */
static int m_remount(void)
{
	int r;
	if (errors_noted()) {
		fprintf(stderr, "msdosfs: errors are noted on it: check it first (fsck.fat -y)\n");
		return -EROFS;
	}
	if ((r = bdev_claim(&dev)) < 0 || (r = make_writable()) < 0)
		return r;
	msdosfs_ops = writable_ops;
	return 0;
}

/* ----------------------------------------------------------- mounting */

static uint16_t le16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t le32(const uint8_t *p) { return le16(p) | (uint32_t)le16(p + 2) << 16; }

static int mount_fs(void)
{
	uint8_t bs[MAX_SECTOR];
	int r;

	if (dev.sector_size > MAX_SECTOR || (r = bdev_read(&dev, 0, 1, bs)) < 0)
		return -EINVAL;
	bps = le16(bs + 11);
	spc = bs[13];
	uint32_t reserved = le16(bs + 14);
	nfats = bs[16];
	root_entries = le16(bs + 17);
	uint32_t total = le16(bs + 19) ? le16(bs + 19) : le32(bs + 32);
	fat_sectors = le16(bs + 22) ? le16(bs + 22) : le32(bs + 36);

	if (bs[510] != 0x55 || bs[511] != 0xaa || bps != dev.sector_size || spc == 0 ||
	    (spc & (spc - 1)) || reserved == 0 || nfats == 0 || fat_sectors == 0 ||
	    total > dev.sectors)
		return -EINVAL;
	cb = bps * spc;
	fat_start = reserved;
	root_start = fat_start + nfats * fat_sectors;
	data_start = root_start + (root_entries * 32 + bps - 1) / bps;
	if (data_start >= total)
		return -EINVAL;
	nclusters = (total - data_start) / spc;
	/* The type follows from the number of clusters alone. */
	fat_type = nclusters < 4085 ? 12 : nclusters < 65525 ? 16 : 32;
	if (fat_type == 32) {
		root_cluster = le32(bs + 44);
		if (!valid_cluster(root_cluster))
			return -EINVAL;
	}
	/* The FAT can hold fewer entries than the size suggests. */
	uint64_t fat_entries = (uint64_t)fat_sectors * bps * 8 / fat_type;
	if (nclusters + 2 > fat_entries)
		nclusters = fat_entries - 2;
	if ((r = bcache_init(&dev, bps, 1024)) < 0)
		return r;

	/* FAT32's FSInfo; a count that cannot be right is recounted. */
	if (fat_type == 32 && (fsinfo_sector = le16(bs + 48)) && fsinfo_sector < reserved) {
		uint32_t v[2];
		if (bcache_io((uint64_t)fsinfo_sector * bps + 488, v, 8, false) == 0) {
			free_count = v[0];
			if (valid_cluster(v[1]))
				free_hint = v[1];
		}
		if (free_count > nclusters) {
			uint32_t n = 0, e;
			for (uint32_t c = 2; c < nclusters + 2; c++)
				if (fat_get(c, &e) == 0 && e == 0)
					n++;
			free_count = n;
			fsinfo_dirty = true;
		}
	} else {
		fsinfo_sector = 0;
	}
	return 0;
}

/* The free count is known on FAT32 (FSInfo); otherwise the FAT is counted once. */
static int m_statfs(struct statvfs *sv)
{
	if (free_count == 0xffffffff) {
		uint32_t n = 0, v;
		for (uint32_t c = 2; c < nclusters + 2; c++) {
			int r = fat_get(c, &v);
			if (r < 0)
				return r;
			n += v == 0;
		}
		free_count = n;
	}
	sv->f_bsize = sv->f_frsize = cb;
	sv->f_blocks = nclusters;
	sv->f_bfree = sv->f_bavail = free_count;
	return 0;
}

static struct fs_ops msdosfs_ops = {
	.concurrent = true,
	.lookup = m_lookup, .put = m_put, .stat = m_stat, .read = m_read,
	.readdir = m_readdir, .write = m_write, .truncate = m_truncate,
	.create = m_create, .mkdir = m_mkdir, .unlink = m_unlink, .rmdir = m_rmdir,
	.rename = m_rename, .utimes = m_utimes, .sync = m_sync, .statfs = m_statfs,
	.unmount = m_unmount, .remount = m_remount,
};

int main(int argc, char **argv)
{
	bool readonly = argc > 2 && strcmp(argv[1], "-r") == 0;
	const char *device = argv[readonly ? 2 : 1];
	int r;

	if (argc < 2 || !device) {
		fprintf(stderr, "usage: msdosfs [-r] device\n");
		return 2;
	}
	if ((r = bdev_open(&dev, device, readonly)) < 0) {
		fprintf(stderr, "msdosfs: %s: %s\n", device,
			r == -EBUSY ? "in use (mounted, or being made or checked)" : strerror(-r));
		return 1;
	}
	if ((r = mount_fs()) < 0) {
		fprintf(stderr, "msdosfs: %s: %s\n", device,
			r == -EINVAL ? "not a FAT file system" : strerror(-r));
		return 1;
	}
	writable_ops = msdosfs_ops;
	if (!readonly && errors_noted()) {
		fprintf(stderr, "msdosfs: %s: errors are noted on it: check it (fsck.fat); "
			"read-only\n", device);
		readonly = true;
	}
	if (readonly) {
		dev.readonly = true;
		msdosfs_ops.write = NULL;
		msdosfs_ops.truncate = NULL;
		msdosfs_ops.create = NULL;
		msdosfs_ops.mkdir = NULL;
		msdosfs_ops.unlink = NULL;
		msdosfs_ops.rmdir = NULL;
		msdosfs_ops.rename = NULL;
		msdosfs_ops.utimes = NULL;
		msdosfs_ops.sync = NULL;
		msdosfs_ops.unmount = NULL;
	} else if ((r = make_writable()) < 0) {
		fprintf(stderr, "msdosfs: %s: %s\n", device, strerror(-r));
		return 1;
	}
	fs_serve(&msdosfs_ops);
}
