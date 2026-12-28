/*
 * fsck.ext2: check (and with -y repair) an ext2, ext3 or ext4 file system.
 *
 *   fsck.ext2 [-n | -y] [-fv] device
 *
 * The passes are e2fsck's:
 *   1. every inode in use: its blocks (block maps or extents), each
 *      within the file system and claimed once, and i_blocks;
 *   2. every directory's entries: well formed, naming inodes in use,
 *      with the right file type;
 *   3. every directory reached from the root, its .. its parent;
 *   4. every inode's link count, against the entries naming it;
 *   5. the bitmaps and free counts, against passes 1 to 4.
 * Checksums (metadata_csum, uninit_bg) are checked as they are read.
 *
 * Repairs (-y): bitmaps, free counts, link counts, i_blocks, file types,
 * entries naming free inodes (removed), .., and checksums.  Damage it
 * cannot undo safely (a block pointer outside the file system, a block
 * claimed twice, an inode nothing names) is reported and left.  So is
 * the orphan list (inodes a crash left half removed) dropped: pass 5
 * frees what they held.  A journal that needs recovery is the server's
 * to replay (ext2fs -R): -p has it do so; otherwise mount and unmount
 * the file system first.
 *
 * -p (preen, at boot) repairs as -y does, but checks only a file system
 * that says it needs it: one where ext2fs found damage (STATE_ERROR), or
 * with no journal, one not cleanly unmounted.  A journal replayed is
 * enough after a crash otherwise.  -f checks all the same.
 *
 * Exits 0 if the file system is clean, 1 if it was repaired, 4 if
 * errors are left, 8 if it could not be checked.
 */
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <inix/server.h>
#include "../../servers/ext2fs/ext2fs.h"

/* What csum.c uses. */
struct ext2_super sb;
unsigned bs, desc_size, inode_size;
bool metadata_csum;
uint32_t csum_seed;

#define RESIZE_INO     7
#define INCOMPAT_KNOWN (INCOMPAT_FILETYPE | INCOMPAT_RECOVER | INCOMPAT_EXTENTS | INCOMPAT_64BIT | \
			INCOMPAT_FLEX_BG | INCOMPAT_CSUM_SEED | INCOMPAT_LARGEDIR | 0x10000 | 0x8000)
#define COMPAT_RESIZE_INODE 0x0010

/* Per inode, what the passes learn. */
enum { I_USED = 1, I_DIR = 2, I_REACHED = 4 };

struct dir {
	uint32_t ino, parent, dotdot;   /* parent: the directory naming it */
};

static int fd;
static const char *device;
static bool repair, preen, verbose;
static int errors, fixed;

static uint64_t nblocks_;
static uint32_t ngroups_, ipg, bpg, first_ino;
static uint8_t *gdt;                    /* the descriptors, as on disk */
static uint8_t *used_map;                   /* blocks claimed (pass 1), a bit each */
static uint8_t *mmap_;                  /* of those, the groups' metadata */
static uint8_t *ftypes;                 /* each inode's FT_* (pass 1) */
static uint8_t *iflags;                 /* I_* per inode */
static uint16_t *links;                 /* entries naming each inode (pass 2) */
static struct dir *dirs;
static uint32_t ndirs_, dirs_cap;
static uint64_t files_used, blocks_claimed;
static bool sb_changed, gdt_changed;

static void fail(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));
static void fail(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fprintf(stderr, "fsck.ext2: ");
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
	exit(8);
}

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

/* An error repair does not touch. */
static void damage(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void damage(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	if (preen)
		printf("%s: ", device);
	vprintf(fmt, ap);
	va_end(ap);
	printf(" (not repaired)\n");
	errors++;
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

static void read_block(uint64_t b, void *buf) { read_at(b * bs, buf, bs); }
static void write_block(uint64_t b, const void *buf) { write_at(b * bs, buf, bs); }

/* ------------------------------------------------------------ descriptors */

static struct ext2_gd *gd(uint32_t g)
{
	return (struct ext2_gd *)(gdt + (size_t)g * desc_size);
}

static bool wide(void) { return desc_size >= 64; }

static uint64_t gd_bbm(uint32_t g)
{
	return gd(g)->block_bitmap | (wide() ? (uint64_t)gd(g)->block_bitmap_hi << 32 : 0);
}

static uint64_t gd_ibm(uint32_t g)
{
	return gd(g)->inode_bitmap | (wide() ? (uint64_t)gd(g)->inode_bitmap_hi << 32 : 0);
}

static uint64_t gd_itab(uint32_t g)
{
	return gd(g)->inode_table | (wide() ? (uint64_t)gd(g)->inode_table_hi << 32 : 0);
}

#define GD_GET32(g, f) (gd(g)->f | (wide() ? (uint32_t)gd(g)->f##_hi << 16 : 0))

static void gd_set32(uint16_t *lo, uint16_t *hi, uint32_t v)
{
	*lo = v;
	if (wide())
		*hi = v >> 16;
}
#define GD_SET32(g, f, v) gd_set32(&gd(g)->f, &gd(g)->f##_hi, (v))

static bool groups_csummed(void)
{
	return metadata_csum || has_ro_compat(RO_COMPAT_GDT_CSUM);
}

static uint64_t group_first(uint32_t g)
{
	return sb.first_data_block + (uint64_t)g * bpg;
}

static uint32_t group_size(uint32_t g)
{
	return g + 1 < ngroups_ ? bpg : nblocks_ - group_first(g);
}

static bool power_of(uint32_t g, uint32_t base)
{
	while (g > 1 && g % base == 0)
		g /= base;
	return g == 1;
}

static bool has_super(uint32_t g)
{
	if (has_compat(COMPAT_SPARSE_SUPER2))
		return g == 0 || g == sb.backup_bgs[0] || g == sb.backup_bgs[1];
	if (!has_ro_compat(RO_COMPAT_SPARSE_SUPER))
		return true;
	return g <= 1 || power_of(g, 3) || power_of(g, 5) || power_of(g, 7);
}

/* ------------------------------------------------------------ the block map */

static bool claimed(uint64_t b) { return used_map[b / 8] & (1 << (b % 8)); }
static void claim(uint64_t b) { used_map[b / 8] |= 1 << (b % 8); }
static bool is_meta(uint64_t b) { return mmap_[b / 8] & (1 << (b % 8)); }
static void claim_meta(uint64_t b)
{
	if (b < nblocks_) {
		claim(b);
		mmap_[b / 8] |= 1 << (b % 8);
	}
}

/* The superblocks, descriptors, bitmaps and inode tables. */
static void claim_metadata(void)
{
	uint32_t gdt_blocks = ((uint64_t)ngroups_ * desc_size + bs - 1) / bs;
	for (uint64_t b = 0; b < sb.first_data_block; b++)
		claim_meta(b);
	for (uint32_t g = 0; g < ngroups_; g++) {
		if (has_super(g)) {
			uint64_t s = group_first(g);
			uint32_t n = 1 + gdt_blocks + sb.reserved_gdt_blocks;
			for (uint32_t i = 0; i < n; i++)
				claim_meta(s + i);
		}
		claim_meta(gd_bbm(g));
		claim_meta(gd_ibm(g));
		uint32_t itb = ((uint64_t)ipg * inode_size + bs - 1) / bs;
		for (uint32_t i = 0; i < itb; i++)
			claim_meta(gd_itab(g) + i);
	}
}

/* ------------------------------------------------------------ inodes */

static uint64_t inode_offset(uint32_t ino)
{
	uint32_t g = (ino - 1) / ipg, i = (ino - 1) % ipg;
	return gd_itab(g) * bs + (uint64_t)i * inode_size;
}

static void read_inode(uint32_t ino, uint8_t *raw)
{
	read_at(inode_offset(ino), raw, inode_size);
}

static void write_inode(uint32_t ino, uint8_t *raw)
{
	inode_csum_set(ino, raw);
	write_at(inode_offset(ino), raw, inode_size);
}

/* A node, for the checksums of what belongs to an inode. */
static struct fs_node *node_of(uint32_t ino, const uint8_t *raw)
{
	static uint8_t space[sizeof(struct fs_node) + 1024];
	struct fs_node *n = (struct fs_node *)space;
	n->ino = ino;
	memcpy(&n->in, raw, inode_size < 1024 ? inode_size : 1024);
	return n;
}

static bool is_fast_symlink(const struct ext2_inode *in)
{
	return (in->mode & 0170000) == 0120000 && in->size_lo < 60 &&
	       !(in->flags & EXTENTS_FL) && (in->blocks_lo == 0 || in->file_acl_lo);
}

static bool has_blocks(const struct ext2_inode *in)
{
	uint16_t t = in->mode & 0170000;
	if (in->flags & INLINE_DATA_FL)
		return false;
	if (t == 0120000)
		return !is_fast_symlink(in);
	return t == 0100000 || t == 0040000 || t == 0;
}

/* Walking an inode's blocks: each one found, data or map. */
struct walk {
	uint32_t ino;
	const uint8_t *raw;
	uint64_t count;                 /* blocks claimed, maps included */
	bool bad;                       /* a pointer outside, or a block claimed twice */
	uint64_t *data;                 /* directories: their data blocks, by logical number */
	uint64_t ndata;
	bool again;                     /* walked before: only collect the blocks */
};

static bool take(struct walk *w, uint64_t b, const char *what)
{
	if (w->again)
		return b >= sb.first_data_block && b < nblocks_;
	if (b < sb.first_data_block || b >= nblocks_) {
		damage("inode %u: a %s block %llu outside the file system", w->ino, what,
		       (unsigned long long)b);
		w->bad = true;
		return false;
	}
	if (claimed(b)) {
		damage("inode %u: block %llu is claimed twice", w->ino, (unsigned long long)b);
		w->bad = true;
		w->count++;
		return false;
	}
	claim(b);
	w->count++;
	blocks_claimed++;
	return true;
}

static void add_data(struct walk *w, uint64_t logical, uint64_t b)
{
	if (!w->data || logical >= 1u << 20)
		return;
	if (logical >= w->ndata) {
		uint64_t n = logical + 64;
		w->data = realloc(w->data, n * sizeof(*w->data));
		memset(w->data + w->ndata, 0, (n - w->ndata) * sizeof(*w->data));
		w->ndata = n;
	}
	w->data[logical] = b;
}

static void walk_indirect(struct walk *w, uint64_t b, int level, uint64_t logical)
{
	if (!take(w, b, "map"))
		return;
	uint32_t per = bs / 4;
	uint32_t *ptrs = malloc(bs);
	read_block(b, ptrs);
	uint64_t span = 1;
	for (int i = 1; i < level; i++)
		span *= per;
	for (uint32_t i = 0; i < per; i++) {
		if (!ptrs[i])
			continue;
		if (level == 1) {
			if (take(w, ptrs[i], "data"))
				add_data(w, logical + i, ptrs[i]);
		} else {
			walk_indirect(w, ptrs[i], level - 1, logical + i * span);
		}
	}
	free(ptrs);
}

static void walk_extents(struct walk *w, const void *node, int depth_left)
{
	const struct ext4_extent_header *h = node;
	if (h->magic != EXT4_EXT_MAGIC || depth_left < 0) {
		if (!w->again)
			damage("inode %u: a bad extent node", w->ino);
		w->bad = true;
		return;
	}
	if (h->depth == 0) {
		const struct ext4_extent *e = (const void *)(h + 1);
		for (uint16_t i = 0; i < h->entries; i++) {
			uint32_t len = e[i].len > 32768 ? e[i].len - 32768 : e[i].len;
			uint64_t start = e[i].start_lo | (uint64_t)e[i].start_hi << 32;
			for (uint32_t k = 0; k < len; k++)
				if (take(w, start + k, "data"))
					add_data(w, (uint64_t)e[i].block + k, start + k);
		}
		return;
	}
	const struct ext4_extent_idx *x = (const void *)(h + 1);
	uint8_t *child = malloc(bs);
	for (uint16_t i = 0; i < h->entries; i++) {
		uint64_t b = x[i].leaf_lo | (uint64_t)x[i].leaf_hi << 32;
		if (!take(w, b, "extent"))
			continue;
		read_block(b, child);
		if (!w->again && !extent_block_csum_ok(node_of(w->ino, w->raw), child))
			damage("inode %u: extent block %llu has a bad checksum", w->ino,
			       (unsigned long long)b);
		if (((struct ext4_extent_header *)child)->depth != h->depth - 1) {
			if (!w->again)
				damage("inode %u: extent block %llu is at the wrong depth", w->ino,
				       (unsigned long long)b);
			w->bad = true;
			continue;
		}
		walk_extents(w, child, depth_left - 1);
	}
	free(child);
}

static void walk_inode(struct walk *w)
{
	const struct ext2_inode *in = (const void *)w->raw;
	uint64_t acl = in->file_acl_lo | (uint64_t)in->file_acl_hi << 32;
	if (acl)
		take(w, acl, "attribute");
	if (!has_blocks(in))
		return;
	if (in->flags & EXTENTS_FL) {
		walk_extents(w, in->block, 5);
		return;
	}
	for (int i = 0; i < NDIR_BLOCKS; i++)
		if (in->block[i] && take(w, in->block[i], "data"))
			add_data(w, i, in->block[i]);
	uint32_t per = bs / 4;
	if (in->block[IND_BLOCK])
		walk_indirect(w, in->block[IND_BLOCK], 1, NDIR_BLOCKS);
	if (in->block[DIND_BLOCK])
		walk_indirect(w, in->block[DIND_BLOCK], 2, NDIR_BLOCKS + per);
	if (in->block[TIND_BLOCK])
		walk_indirect(w, in->block[TIND_BLOCK], 3, NDIR_BLOCKS + per + (uint64_t)per * per);
}

/* ------------------------------------------------------------ pass 1 */

static uint8_t mode_type(uint16_t mode)
{
	switch (mode & 0170000) {
	case 0100000: return FT_REG;
	case 0040000: return FT_DIR;
	case 0020000: return FT_CHR;
	case 0060000: return FT_BLK;
	case 0010000: return FT_FIFO;
	case 0140000: return FT_SOCK;
	case 0120000: return FT_SYMLINK;
	}
	return FT_UNKNOWN;
}


static uint64_t i_blocks(const struct ext2_inode *in)
{
	uint64_t n = in->blocks_lo;
	if (has_ro_compat(RO_COMPAT_HUGE_FILE))
		n |= (uint64_t)in->blocks_hi << 32;
	return in->flags & HUGE_FILE_FL ? n * (bs / 512) : n;
}

static void set_i_blocks(struct ext2_inode *in, uint64_t sectors)
{
	if (in->flags & HUGE_FILE_FL)
		sectors /= bs / 512;
	in->blocks_lo = sectors;
	in->blocks_hi = sectors >> 32;
}

static void add_dir(uint32_t ino)
{
	if (ndirs_ == dirs_cap) {
		dirs_cap = dirs_cap ? 2 * dirs_cap : 256;
		dirs = realloc(dirs, dirs_cap * sizeof(*dirs));
	}
	dirs[ndirs_++] = (struct dir){ ino, 0, 0 };
}

static void pass1(void)
{
	uint8_t *table = malloc((size_t)ipg * inode_size);
	for (uint32_t g = 0; g < ngroups_; g++) {
		uint32_t limit = ipg;
		if (groups_csummed()) {
			if (gd(g)->flags & BG_INODE_UNINIT)
				limit = 0;
			else if (GD_GET32(g, itable_unused) <= ipg)
				limit = ipg - GD_GET32(g, itable_unused);
		}
		if (limit)
			read_at(gd_itab(g) * bs, table, (size_t)limit * inode_size);
		for (uint32_t i = 0; i < limit; i++) {
			uint32_t ino = g * ipg + i + 1;
			uint8_t *raw = table + (size_t)i * inode_size;
			struct ext2_inode *in = (void *)raw;
			bool reserved = ino < first_ino;
			if (!reserved && in->links_count == 0)
				continue;
			if (reserved)
				iflags[ino] |= I_USED;
			if (reserved && (in->mode == 0 && in->blocks_lo == 0))
				continue;
			if (ino == RESIZE_INO) {
				/* (Its blocks are the reserved descriptors, claimed already.) */
				if (in->block[DIND_BLOCK] && in->block[DIND_BLOCK] < nblocks_)
					claim(in->block[DIND_BLOCK]);
				continue;
			}
			iflags[ino] |= I_USED;
			if (!inode_csum_ok(ino, raw) &&
			    problem("inode %u has a bad checksum", ino))
				write_inode(ino, raw);
			uint16_t type = in->mode & 0170000;
			ftypes[ino] = mode_type(in->mode);
			if (!reserved && type != 0100000 && type != 0040000 && type != 0120000 &&
			    type != 0020000 && type != 0060000 && type != 0010000 && type != 0140000)
				damage("inode %u has a bad mode %o", ino, in->mode);
			struct walk w = { .ino = ino, .raw = raw };
			if (type == 0040000) {
				iflags[ino] |= I_DIR;
				add_dir(ino);
				w.data = calloc(64, sizeof(*w.data));
				w.ndata = 64;
			}
			walk_inode(&w);
			free(w.data);
			uint64_t sectors = w.count * (bs / 512);
			if (!w.bad && has_blocks(in) && i_blocks(in) != sectors &&
			    problem("inode %u: i_blocks is %llu, counted %llu", ino,
				    (unsigned long long)i_blocks(in), (unsigned long long)sectors)) {
				set_i_blocks(in, sectors);
				write_inode(ino, raw);
			}
		}
	}
	free(table);
}

/* ------------------------------------------------------------ pass 2 */

static struct dir *find_dir(uint32_t ino)
{
	/* (dirs is in inode order: pass 1 found them so.) */
	uint32_t lo = 0, hi = ndirs_;
	while (lo < hi) {
		uint32_t mid = (lo + hi) / 2;
		if (dirs[mid].ino < ino)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo < ndirs_ && dirs[lo].ino == ino ? &dirs[lo] : NULL;
}

/* Each entry of one directory block; true if the block was changed. */
static bool check_dir_block(struct dir *d, uint8_t *block, uint64_t logical, uint64_t b)
{
	bool changed = false;
	uint32_t at = 0, n = 0;
	while (at + 8 <= bs) {
		struct ext2_dirent *e = (void *)(block + at);
		if (e->rec_len < 8 || e->rec_len % 4 || at + e->rec_len > bs ||
		    (e->inode && 8u + e->name_len > e->rec_len)) {
			if (problem("directory %u, block %llu: a bad entry at %u", d->ino,
				    (unsigned long long)logical, at)) {
				/* (The rest of the block becomes one empty entry.) */
				e->inode = 0;
				e->rec_len = bs - at;
				if (dir_block_has_tail(block) && bs - at > DIR_TAIL_SIZE)
					e->rec_len -= DIR_TAIL_SIZE;
				e->name_len = 0;
				changed = true;
			}
			break;
		}
		if (e->inode) {
			bool dot = logical == 0 && n == 0, dotdot = logical == 0 && n == 1;
			if (e->inode > sb.inodes_count || !(iflags[e->inode] & I_USED) ||
			    (e->inode < first_ino && e->inode != ROOT_INO)) {
				if (problem("directory %u: '%.*s' names inode %u, which is not in use",
					    d->ino, e->name_len, e->name, e->inode)) {
					e->inode = 0;
					changed = true;
				}
			} else {
				links[e->inode]++;
				if (dot && e->inode != d->ino &&
				    problem("directory %u: its '.' names inode %u", d->ino, e->inode)) {
					links[e->inode]--;
					links[d->ino]++;
					e->inode = d->ino;
					changed = true;
				}
				if (dotdot)
					d->dotdot = e->inode;
				if (!dot && !dotdot && (iflags[e->inode] & I_DIR)) {
					struct dir *child = find_dir(e->inode);
					if (child && child->parent && child->parent != d->ino)
						damage("directory %u is named in directories %u and %u",
						       e->inode, child->parent, d->ino);
					else if (child)
						child->parent = d->ino;
				}
				if (has_incompat(INCOMPAT_FILETYPE)) {
					uint8_t want = ftypes[e->inode];
					if (e->file_type != want &&
					    problem("directory %u: '%.*s' has file type %u, not %u", d->ino,
						    e->name_len, e->name, e->file_type, want)) {
						e->file_type = want;
						changed = true;
					}
				}
			}
		}
		at += e->rec_len;
		n++;
	}
	(void)b;
	return changed;
}

static void pass2(void)
{
	uint8_t *raw = malloc(inode_size), *block = malloc(bs);
	for (uint32_t k = 0; k < ndirs_; k++) {
		struct dir *d = &dirs[k];
		read_inode(d->ino, raw);
		struct ext2_inode *in = (void *)raw;
		if (in->flags & INLINE_DATA_FL)
			continue;               /* (the entries are in the inode: not checked) */
		/* The data blocks, by logical number (walked again, not claimed again). */
		struct walk w = { .ino = d->ino, .raw = raw, .data = calloc(64, sizeof(uint64_t)),
				  .ndata = 64, .again = true };
		walk_inode(&w);
		struct fs_node *node = node_of(d->ino, raw);
		for (uint64_t l = 0; l < w.ndata; l++) {
			if (!w.data[l])
				continue;
			read_block(w.data[l], block);
			if (!dir_block_csum_ok(node, block) &&
			    problem("directory %u, block %llu: a bad checksum", d->ino,
				    (unsigned long long)l)) {
				dir_block_csum_set(node, block);
				write_block(w.data[l], block);
			}
			if (check_dir_block(d, block, l, w.data[l]) && repair) {
				dir_block_csum_set(node, block);
				write_block(w.data[l], block);
			}
		}
		free(w.data);
	}
	free(raw);
	free(block);
}

/* ------------------------------------------------------------ pass 3 */

/* Set a directory's .. entry (the second in its first block) to parent. */
static void fix_dotdot(struct dir *d, uint32_t parent)
{
	uint8_t *raw = malloc(inode_size), *block = malloc(bs);
	read_inode(d->ino, raw);
	struct walk w = { .ino = d->ino, .raw = raw, .data = calloc(64, sizeof(uint64_t)), .ndata = 64,
			  .again = true };
	walk_inode(&w);
	if (w.data[0]) {
		read_block(w.data[0], block);
		struct ext2_dirent *dot = (void *)block;
		if (dot->rec_len >= 12 && dot->rec_len < bs) {
			struct ext2_dirent *dd = (void *)(block + dot->rec_len);
			if (dd->name_len == 2 && !memcmp(dd->name, "..", 2)) {
				links[dd->inode]--;
				dd->inode = parent;
				links[parent]++;
				dir_block_csum_set(node_of(d->ino, raw), block);
				write_block(w.data[0], block);
			}
		}
	}
	free(w.data);
	free(raw);
	free(block);
}

static void pass3(void)
{
	struct dir *root = find_dir(ROOT_INO);
	if (!root)
		fail("%s: the root is not a directory", device);
	root->parent = ROOT_INO;
	/* Reached: each directory whose chain of parents ends at the root. */
	for (uint32_t k = 0; k < ndirs_; k++) {
		struct dir *d = &dirs[k];
		uint32_t steps = 0;
		struct dir *p = d;
		while (p && p->ino != ROOT_INO && p->parent && steps++ < ndirs_)
			p = find_dir(p->parent);
		if (p && p->ino == ROOT_INO) {
			iflags[d->ino] |= I_REACHED;
		} else {
			damage("directory %u is not reached from the root", d->ino);
			continue;
		}
		if (d->dotdot != d->parent &&
		    problem("directory %u: its '..' names %u, not its parent %u", d->ino, d->dotdot,
			    d->parent))
			fix_dotdot(d, d->parent);
	}
}

/* ------------------------------------------------------------ pass 4 */

/*
 * The inodes the superblock names, past first_ino: the quota files and
 * the orphan file.  Each has one link that is no directory entry.
 */
static bool special_inode(uint32_t ino)
{
	static const unsigned offsets[] = { 0x240, 0x244, 0x26c, 0x280 };
	const uint8_t *raw = (const uint8_t *)&sb;
	for (size_t i = 0; i < sizeof(offsets) / sizeof(offsets[0]); i++) {
		uint32_t v;
		memcpy(&v, raw + offsets[i], 4);
		if (v == ino)
			return true;
	}
	return false;
}

static void pass4(void)
{
	uint8_t *raw = malloc(inode_size);
	for (uint32_t ino = 1; ino <= sb.inodes_count; ino++) {
		if (!(iflags[ino] & I_USED) || (ino < first_ino && ino != ROOT_INO) ||
		    special_inode(ino))
			continue;
		if (links[ino] == 0) {
			damage("inode %u is in use, but no directory names it", ino);
			continue;
		}
		read_inode(ino, raw);
		struct ext2_inode *in = (void *)raw;
		uint32_t want = links[ino];
		/* (dir_nlink: a directory with too many links to count has 1.) */
		if ((iflags[ino] & I_DIR) && want > LINK_MAX_COUNT && has_ro_compat(RO_COMPAT_DIR_NLINK))
			want = 1;
		if (in->links_count != want &&
		    !((iflags[ino] & I_DIR) && in->links_count == 1 && has_ro_compat(RO_COMPAT_DIR_NLINK)) &&
		    problem("inode %u: its link count is %u, counted %u", ino, in->links_count, want)) {
			in->links_count = want;
			write_inode(ino, raw);
		}
	}
	free(raw);
}

/* ------------------------------------------------------------ pass 5 */

/* Check (or with set, store) the bitmaps' checksums; uninit ones are not checked. */
static void bitmap_csums(uint32_t g, const uint8_t *bbm, const uint8_t *ibm, bool set)
{
	if (!metadata_csum)
		return;
	if (!set && (gd(g)->flags & (BG_BLOCK_UNINIT | BG_INODE_UNINIT)))
		return;
	uint32_t bc = crc32c(csum_seed, bbm, bpg / 8), ic = crc32c(csum_seed, ibm, ipg / 8);
	struct ext2_gd *d = gd(g);
	uint32_t bstored = d->block_bitmap_csum | (wide() ? (uint32_t)d->block_bitmap_csum_hi << 16 : 0);
	uint32_t istored = d->inode_bitmap_csum | (wide() ? (uint32_t)d->inode_bitmap_csum_hi << 16 : 0);
	if (!wide()) {
		bc &= 0xffff;
		ic &= 0xffff;
	}
	if (set || bc != bstored || ic != istored) {
		if (!set && !problem("group %u: a bitmap has a bad checksum", g))
			return;
		d->block_bitmap_csum = bc;
		d->inode_bitmap_csum = ic;
		if (wide()) {
			d->block_bitmap_csum_hi = bc >> 16;
			d->inode_bitmap_csum_hi = ic >> 16;
		}
		gdt_changed = true;
	}
}

static void pass5(void)
{
	uint8_t *bbm = malloc(bs), *ibm = malloc(bs), *want_b = malloc(bs), *want_i = malloc(bs);
	uint64_t free_blocks = 0, free_inodes = 0;
	for (uint32_t g = 0; g < ngroups_; g++) {
		uint32_t n = group_size(g);
		/* What the bitmaps should be. */
		memset(want_b, 0, bs);
		uint32_t used_b = 0;
		for (uint32_t i = 0; i < bpg; i++) {
			if (i >= n || claimed(group_first(g) + i)) {
				want_b[i / 8] |= 1 << (i % 8);
				used_b += i < n;
			}
		}
		memset(want_i, 0, bs);
		uint32_t used_i = 0, dirs_in = 0, last_used = 0;
		for (uint32_t i = 0; i < ipg; i++) {
			uint32_t ino = g * ipg + i + 1;
			if (iflags[ino] & I_USED) {
				want_i[i / 8] |= 1 << (i % 8);
				used_i++;
				last_used = i + 1;
				dirs_in += (iflags[ino] & I_DIR) != 0;
			}
		}
		/* (Past ipg, the bitmap is padding, all set.) */
		for (uint32_t i = ipg; i < 8 * bs; i++)
			want_i[i / 8] |= 1 << (i % 8);
		for (uint32_t i = bpg; i < 8 * bs; i++)
			want_b[i / 8] |= 1 << (i % 8);

		bool block_uninit = groups_csummed() && (gd(g)->flags & BG_BLOCK_UNINIT);
		bool inode_uninit = groups_csummed() && (gd(g)->flags & BG_INODE_UNINIT);
		if (block_uninit) {
			/* An unwritten bitmap: in use, only the metadata in the group. */
			memset(bbm, 0, bs);
			for (uint32_t i = 0; i < 8 * bs; i++)
				if (i >= n || is_meta(group_first(g) + i))
					bbm[i / 8] |= 1 << (i % 8);
		} else {
			read_block(gd_bbm(g), bbm);
		}
		if (inode_uninit)
			memset(ibm, 0, ipg / 8);
		else
			read_block(gd_ibm(g), ibm);
		bitmap_csums(g, bbm, ibm, false);

		if (memcmp(bbm, want_b, bpg / 8)) {
			uint32_t plus = 0, minus = 0;
			for (uint32_t i = 0; i < n; i++) {
				bool on = bbm[i / 8] & (1 << (i % 8)), want = want_b[i / 8] & (1 << (i % 8));
				plus += want && !on;
				minus += on && !want;
			}
			if ((plus || minus) &&
			    problem("group %u: the block bitmap is wrong (%u blocks in use marked free, %u free marked in use)",
				    g, plus, minus)) {
				write_block(gd_bbm(g), want_b);
				if (block_uninit)
					gd(g)->flags &= ~BG_BLOCK_UNINIT;
				memcpy(bbm, want_b, bs);
				bitmap_csums(g, bbm, inode_uninit ? want_i : ibm, true);
				gdt_changed = true;
			}
		}
		if (memcmp(ibm, want_i, ipg / 8)) {
			if (problem("group %u: the inode bitmap is wrong", g)) {
				write_block(gd_ibm(g), want_i);
				if (inode_uninit)
					gd(g)->flags &= ~BG_INODE_UNINIT;
				memcpy(ibm, want_i, bs);
				bitmap_csums(g, bbm, ibm, true);
				gdt_changed = true;
			}
		}
		if (GD_GET32(g, free_blocks) != n - used_b &&
		    problem("group %u: %u free blocks, counted %u", g, GD_GET32(g, free_blocks),
			    n - used_b)) {
			GD_SET32(g, free_blocks, n - used_b);
			gdt_changed = true;
		}
		if (GD_GET32(g, free_inodes) != ipg - used_i &&
		    problem("group %u: %u free inodes, counted %u", g, GD_GET32(g, free_inodes),
			    ipg - used_i)) {
			GD_SET32(g, free_inodes, ipg - used_i);
			gdt_changed = true;
		}
		if (GD_GET32(g, used_dirs) != dirs_in &&
		    problem("group %u: %u directories, counted %u", g, GD_GET32(g, used_dirs), dirs_in)) {
			GD_SET32(g, used_dirs, dirs_in);
			gdt_changed = true;
		}
		if (groups_csummed() && GD_GET32(g, itable_unused) > ipg - last_used &&
		    problem("group %u: %u inodes unused at the end of the table, but %u are", g,
			    GD_GET32(g, itable_unused), ipg - last_used)) {
			GD_SET32(g, itable_unused, ipg - last_used);
			gdt_changed = true;
		}
		free_blocks += n - used_b;
		free_inodes += ipg - used_i;
		files_used += used_i;
	}
	uint64_t sb_free = sb.free_blocks_lo | (has_incompat(INCOMPAT_64BIT) ?
						 (uint64_t)sb.free_blocks_hi << 32 : 0);
	if (sb_free != free_blocks &&
	    problem("%llu free blocks, counted %llu", (unsigned long long)sb_free,
		    (unsigned long long)free_blocks)) {
		sb.free_blocks_lo = free_blocks;
		sb.free_blocks_hi = free_blocks >> 32;
		sb_changed = true;
	}
	if (sb.free_inodes != free_inodes &&
	    problem("%u free inodes, counted %llu", sb.free_inodes, (unsigned long long)free_inodes)) {
		sb.free_inodes = free_inodes;
		sb_changed = true;
	}
	free(bbm);
	free(ibm);
	free(want_b);
	free(want_i);
}

/* ------------------------------------------------------------ orphans */

/*
 * The orphan list (chained through i_dtime): inodes unlinked while open
 * or being truncated when the system stopped, which mounting would
 * finish.  Checking, the unlinked ones are free (pass 1 passes over an
 * inode with no links; pass 5 frees its blocks), and a truncation is
 * left undone (the blocks past the end stay the file's): so the list
 * is dropped, lest a mount free them again.
 */
static void drop_orphans(void)
{
	uint8_t *raw = malloc(inode_size);
	uint32_t ino = sb.last_orphan;

	if (!raw)
		fail("out of memory");
	for (uint32_t k = 0; ino >= first_ino && ino <= sb.inodes_count && k < sb.inodes_count;
	     k++) {
		read_inode(ino, raw);
		struct ext2_inode *in = (void *)raw;
		uint32_t next = in->dtime;
		if (problem("inode %u: an orphan, left %s", ino,
			    in->links_count ? "being truncated" : "unlinked")) {
			in->dtime = in->links_count ? 0 : sb.wtime;
			write_inode(ino, raw);
		}
		ino = next;
	}
	if (repair) {
		sb.last_orphan = 0;
		sb_changed = true;
	}
	free(raw);
}

/* ------------------------------------------------------------ main */

static void open_device(void)
{
	fd = open(device, repair ? O_RDWR : O_RDONLY);
	if (fd < 0)
		fail("%s: %s", device, strerror(errno));
	/* Repairing a disk: ours alone to write while we do (not mounted). */
	struct stat st;
	if (repair && fstat(fd, &st) == 0 && S_ISBLK(st.st_mode) &&
	    (errno = -blk_claim_fd(fd)) != 0)
		fail("%s: %s", device, errno == EBUSY ? "in use (mounted?)" : strerror(errno));
}

static void read_super(void)
{
	read_at(1024, &sb, sizeof(sb));
	if (sb.magic != EXT2_MAGIC || sb.log_block_size > 6 || !sb.blocks_per_group ||
	    !sb.inodes_per_group)
		fail("%s: not an ext2 file system", device);
	bs = 1024u << sb.log_block_size;
	inode_size = sb.rev_level ? sb.inode_size : 128;
	first_ino = sb.rev_level ? sb.first_ino : 11;
	desc_size = has_incompat(INCOMPAT_64BIT) && sb.desc_size >= 64 ? sb.desc_size : 32;
	if (inode_size < 128 || inode_size > bs || (inode_size & (inode_size - 1)))
		fail("%s: a bad inode size %u", device, inode_size);
	if (sb.feature_incompat & ~INCOMPAT_KNOWN)
		fail("%s: features it does not know (incompat %#x)", device,
		     sb.feature_incompat & ~INCOMPAT_KNOWN);
	metadata_csum = has_ro_compat(RO_COMPAT_METADATA_CSUM);
	csum_seed = has_incompat(INCOMPAT_CSUM_SEED) ? sb.checksum_seed : crc32c(~0u, sb.uuid, 16);
	if (metadata_csum && super_csum(&sb) != sb.checksum)
		fail("%s: the superblock has a bad checksum", device);
}

/*
 * -p: have the server replay the journal (ext2fs -R, which finishes the
 * orphans too), the disk ours again after.  Whether it did.
 */
static bool recover(void)
{
	char *args[] = { "ext2fs", "-R", (char *)device, NULL };
	extern char **environ;
	pid_t pid;
	int status;

	close(fd);
	if (posix_spawn(&pid, "/sbin/ext2fs", NULL, NULL, args, environ) != 0 ||
	    waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
		return false;
	open_device();
	read_super();
	return !has_incompat(INCOMPAT_RECOVER);
}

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
			fprintf(stderr, "usage: fsck.ext2 [-n | -p | -y] [-fv] device\n");
			return 8;
		}
	}
	if (optind != argc - 1) {
		fprintf(stderr, "usage: fsck.ext2 [-n | -p | -y] [-fv] device\n");
		return 8;
	}
	device = argv[optind];
	open_device();
	csum_init();
	read_super();
	if (has_incompat(INCOMPAT_RECOVER) && !(preen && recover())) {
		printf("%s: the journal holds transactions: mount it (and unmount) to replay them\n",
		       device);
		return 4;
	}
	if (preen && !force && !(sb.state & STATE_ERROR) &&
	    (has_compat(COMPAT_HAS_JOURNAL) || (sb.state & STATE_VALID))) {
		printf("%s: clean\n", device);
		return 0;
	}
	nblocks_ = sb.blocks_count_lo | (has_incompat(INCOMPAT_64BIT) ?
					 (uint64_t)sb.blocks_count_hi << 32 : 0);
	bpg = sb.blocks_per_group;
	ipg = sb.inodes_per_group;
	if (bpg > 8 * bs || ipg > 8 * bs || nblocks_ <= sb.first_data_block)
		fail("%s: a bad superblock", device);
	ngroups_ = (nblocks_ - sb.first_data_block + bpg - 1) / bpg;
	if ((uint64_t)ngroups_ * ipg != sb.inodes_count)
		fail("%s: %u inodes, but %u groups of %u", device, sb.inodes_count, ngroups_, ipg);

	size_t gdt_bytes = ((size_t)ngroups_ * desc_size + bs - 1) / bs * bs;
	gdt = malloc(gdt_bytes);
	used_map = calloc((nblocks_ + 7) / 8, 1);
	mmap_ = calloc((nblocks_ + 7) / 8, 1);
	ftypes = calloc(sb.inodes_count + 1, 1);
	iflags = calloc(sb.inodes_count + 1, 1);
	links = calloc(sb.inodes_count + 1, sizeof(*links));
	if (!gdt || !used_map || !mmap_ || !ftypes || !iflags || !links)
		fail("out of memory");
	read_at((uint64_t)(sb.first_data_block + 1) * bs, gdt, gdt_bytes);
	for (uint32_t g = 0; g < ngroups_; g++) {
		if (gd_bbm(g) >= nblocks_ || gd_ibm(g) >= nblocks_ ||
		    gd_itab(g) >= nblocks_)
			fail("%s: group %u's descriptor points outside the file system", device, g);
		if (groups_csummed() && gd(g)->checksum != gd_csum(g, gd(g)) &&
		    problem("group %u's descriptor has a bad checksum", g))
			gdt_changed = true;
	}

	if (sb.last_orphan)
		drop_orphans();
	claim_metadata();
	pass1();
	pass2();
	pass3();
	pass4();
	pass5();

	if (repair && gdt_changed) {
		for (uint32_t g = 0; g < ngroups_; g++)
			gd(g)->checksum = groups_csummed() ? gd_csum(g, gd(g)) : 0;
		write_at((uint64_t)(sb.first_data_block + 1) * bs, gdt, gdt_bytes);
	}
	if (repair) {
		/* Clean, or to be checked again (-p) at the next boot. */
		uint16_t state = errors ? sb.state | STATE_ERROR
					: (sb.state | STATE_VALID) & ~STATE_ERROR;
		sb_changed |= state != sb.state;
		sb.state = state;
	}
	if (repair && (sb_changed || fixed)) {
		if (metadata_csum)
			sb.checksum = super_csum(&sb);
		write_at(1024, &sb, sizeof(sb));
	}
	if (repair && fixed)
		fsync(fd);
	uint64_t free_blocks = sb.free_blocks_lo | (has_incompat(INCOMPAT_64BIT) ?
						     (uint64_t)sb.free_blocks_hi << 32 : 0);
	printf("%s: %llu/%u files, %llu/%llu blocks%s\n", device, (unsigned long long)files_used,
	       sb.inodes_count, (unsigned long long)(nblocks_ - free_blocks),
	       (unsigned long long)nblocks_, errors ? ": errors left" : fixed ? ": repaired" : "");
	(void)verbose;
	return errors ? 4 : fixed ? 1 : 0;
}
