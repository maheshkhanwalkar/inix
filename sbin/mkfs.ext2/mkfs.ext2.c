/*
 * mkfs.ext2: make an ext2, ext3 (-j, -t ext3) or ext4 (-t ext4) file system.
 *
 *   mkfs.ext2 [-Fjq] [-b block-size] [-i bytes-per-inode] [-I inode-size]
 *             [-L label] [-m reserved-percent] [-N inodes] [-t type]
 *             device [blocks]
 *
 * The layout is ext2's: groups of 8 * block-size blocks, each with a
 * block bitmap, an inode bitmap and an inode table, and copies of the
 * superblock and group descriptors in groups 0, 1 and the powers of 3,
 * 5 and 7 (sparse_super).  With uninit_bg the group descriptors carry a
 * checksum and unused inode tables need not be zeroed, so only group 0's
 * is written: a large disk is made quickly.  The root directory and
 * lost+found are made, and with -j a journal (inode 8).
 *
 * The blocks it allocates (directories, the journal and its indirect
 * blocks) are one run from the end of group 0's inode table, skipping
 * the metadata of the groups it crosses; each group's bitmap is made as
 * the group is written.
 *
 * ext4 is ext3 with the features the file system server writes: files
 * in extents (new ones: what mkfs makes itself is mapped as before, as
 * an ext4 file may be), huge files, directories of any number of links,
 * the inodes' large part, and CRC32C checksums on all the metadata
 * (metadata_csum, in place of uninit_bg's CRC16 on the descriptors):
 * the superblock, descriptors, bitmaps, inodes and directory blocks,
 * whose last 12 bytes are then an empty entry holding it.  Not flex_bg
 * (the layout stays ext2's), nor 64bit, which a disk under 16 TiB of
 * 4 KiB blocks does not need.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <inix/server.h>
#include "../../servers/ext2fs/ext2fs.h"

/* What csum.c uses. */
struct ext2_super sb;
unsigned bs, desc_size = 32, inode_size = 256;
bool metadata_csum;
uint32_t csum_seed;

#define FIRST_INO      11
#define LOST_FOUND_INO 11
#define JOURNAL_INO    8
#define JBD2_MAGIC     0xc03b3998

static int fd;
static const char *device;
static uint64_t blocks;                 /* in the file system */
static uint32_t first_data_block, bpg, ipg, ngroups_, itb, gdt_blocks;
static uint32_t alloc_start, alloc_next;        /* the run of allocated blocks */
static bool quiet;

/* The checksum seed and its use (csum.c) take a node: the inode's number alone matters here. */
static struct fs_node *node(uint32_t ino)
{
	static struct fs_node n;
	n.ino = ino;
	n.in.generation = 0;
	return &n;
}

static void die(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));
static void die(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fprintf(stderr, "mkfs.ext2: ");
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
	exit(1);
}

static void write_at(uint64_t off, const void *buf, size_t n)
{
	const uint8_t *p = buf;
	while (n > 0) {
		ssize_t w = pwrite(fd, p, n, off);
		if (w <= 0)
			die("%s: writing at %llu: %s", device, (unsigned long long)off,
			    w < 0 ? strerror(errno) : "nothing written");
		p += w;
		off += w;
		n -= w;
	}
}

static void write_block(uint64_t b, const void *buf)
{
	write_at(b * bs, buf, bs);
}

static void zero_blocks(uint64_t b, uint64_t n)
{
	static uint8_t zeros[65536];
	uint64_t off = b * bs, len = n * bs;
	while (len > 0) {
		size_t k = len < sizeof(zeros) ? len : sizeof(zeros);
		write_at(off, zeros, k);
		off += k;
		len -= k;
	}
}

/* ------------------------------------------------------------ the layout */

static bool power_of(uint32_t g, uint32_t base)
{
	while (g > 1 && g % base == 0)
		g /= base;
	return g == 1;
}

/* Groups with a copy of the superblock (sparse_super). */
static bool has_super(uint32_t g)
{
	return g <= 1 || power_of(g, 3) || power_of(g, 5) || power_of(g, 7);
}

static uint64_t group_start(uint32_t g)
{
	return first_data_block + (uint64_t)g * bpg;
}

static uint32_t group_blocks(uint32_t g)
{
	return g + 1 < ngroups_ ? bpg : blocks - group_start(g);
}

/* Where a group's bitmaps and inode table are. */
static uint64_t block_bitmap(uint32_t g)
{
	return group_start(g) + (has_super(g) ? 1 + gdt_blocks : 0);
}

static uint64_t inode_bitmap(uint32_t g) { return block_bitmap(g) + 1; }
static uint64_t inode_table(uint32_t g) { return block_bitmap(g) + 2; }

static uint32_t overhead(uint32_t g)
{
	return (has_super(g) ? 1 + gdt_blocks : 0) + 2 + itb;
}

/* Is block b a group's metadata? */
static bool is_metadata(uint64_t b)
{
	if (b < first_data_block)
		return true;
	uint32_t g = (b - first_data_block) / bpg;
	return b < group_start(g) + overhead(g);
}

/* The next block of the run. */
static uint32_t alloc_block(void)
{
	while (alloc_next < blocks && is_metadata(alloc_next))
		alloc_next++;
	if (alloc_next >= blocks)
		die("the file system is too small");
	return alloc_next++;
}

static bool allocated(uint64_t b)
{
	return b >= alloc_start && b < alloc_next && !is_metadata(b);
}

static void layout(uint64_t want_inodes_ratio, uint32_t inodes_wanted)
{
	for (;;) {
		bpg = 8 * bs;
		ngroups_ = (blocks - first_data_block + bpg - 1) / bpg;
		gdt_blocks = (ngroups_ * 32 + bs - 1) / bs;
		uint64_t inodes = inodes_wanted ? inodes_wanted : blocks * bs / want_inodes_ratio;
		uint32_t per_block = bs / inode_size;
		uint64_t per_group = (inodes + ngroups_ - 1) / ngroups_;
		if (per_group < 16)
			per_group = 16;
		/* Whole inode table blocks, and whole bytes of the bitmap. */
		uint32_t unit = per_block > 8 ? per_block : 8;
		per_group = (per_group + unit - 1) / unit * unit;
		if (per_group > 8 * bs)
			per_group = 8 * bs / unit * unit;
		ipg = per_group;
		itb = ipg / per_block;
		/* A last group too small for its own metadata (and some room) goes. */
		uint32_t last = ngroups_ - 1;
		if (ngroups_ > 1 && group_blocks(last) < overhead(last) + 50) {
			blocks = group_start(last);
			continue;
		}
		if (group_blocks(last) < overhead(last) + 50)
			die("%s is too small", device);
		return;
	}
}

/* ------------------------------------------------------------ inodes */

static uint8_t *itable0;               /* group 0's inode table, written at the end */

static struct ext2_inode *inode(uint32_t ino)
{
	return (struct ext2_inode *)(itable0 + (size_t)(ino - 1) * inode_size);
}

static void init_inode(uint32_t ino, uint16_t mode, uint16_t links, uint32_t now)
{
	struct ext2_inode *in = inode(ino);
	in->mode = mode;
	in->links_count = links;
	in->atime = in->ctime = in->mtime = now;
	if (inode_size > 128) {
		uint16_t extra = 32;
		memcpy((uint8_t *)in + I_EXTRA_ISIZE, &extra, 2);
	}
}

/* Map n blocks of an inode: direct, then indirect and double indirect. */
static void map_blocks(uint32_t ino, uint32_t n, uint32_t *data)
{
	struct ext2_inode *in = inode(ino);
	uint32_t per = bs / 4, meta = 0;
	if (n > 12 + per + (uint64_t)per * per)
		die("internal: %u blocks is too many to map", n);
	uint32_t *ind = calloc(per, 4), *dind = calloc(per, 4), *sub = calloc(per, 4);
	uint32_t sub_blk = 0;
	for (uint32_t l = 0; l < n; l++) {
		if (l == 12) {
			in->block[IND_BLOCK] = alloc_block();
			meta++;
		}
		if (l == 12 + per) {
			in->block[DIND_BLOCK] = alloc_block();
			meta++;
		}
		if (l >= 12 + per && (l - 12 - per) % per == 0) {
			if (sub_blk)
				write_block(sub_blk, sub);
			memset(sub, 0, bs);
			sub_blk = dind[(l - 12 - per) / per] = alloc_block();
			meta++;
		}
		data[l] = alloc_block();
		if (l < 12)
			in->block[l] = data[l];
		else if (l < 12 + per)
			ind[l - 12] = data[l];
		else
			sub[(l - 12 - per) % per] = data[l];
	}
	if (in->block[IND_BLOCK])
		write_block(in->block[IND_BLOCK], ind);
	if (sub_blk)
		write_block(sub_blk, sub);
	if (in->block[DIND_BLOCK])
		write_block(in->block[DIND_BLOCK], dind);
	in->size_lo = n * bs;
	in->blocks_lo = (uint64_t)(n + meta) * (bs / 512);
	free(ind);
	free(dind);
	free(sub);
}

static void put_dirent(uint8_t *block, size_t *at, uint32_t ino, const char *name, size_t rec_len)
{
	struct ext2_dirent *d = (void *)(block + *at);
	d->inode = ino;
	d->name_len = strlen(name);
	d->file_type = ino ? FT_DIR : FT_UNKNOWN;
	d->rec_len = rec_len ? rec_len : (8 + d->name_len + 3) & ~3u;
	memcpy(d->name, name, d->name_len);
	*at += d->rec_len;
}

/* Where a directory block's entries end (with checksums, its tail follows). */
static size_t dir_end(void)
{
	return metadata_csum ? bs - DIR_TAIL_SIZE : bs;
}

/* Write a directory's block: with checksums, its tail and the checksum first. */
static void write_dir_block(uint32_t dir, uint32_t b, uint8_t *block)
{
	if (metadata_csum) {
		struct ext2_dirent *t = (void *)(block + bs - DIR_TAIL_SIZE);
		memset(t, 0, DIR_TAIL_SIZE);
		t->rec_len = DIR_TAIL_SIZE;
		t->file_type = DIR_TAIL_FT;
		dir_block_csum_set(node(dir), block);
	}
	write_block(b, block);
}

static void make_dirs(uint32_t now)
{
	uint8_t *block = calloc(1, bs);
	size_t at = 0;

	/* /: ., .., lost+found. */
	uint32_t root_blk;
	init_inode(ROOT_INO, 040755, 3, now);
	map_blocks(ROOT_INO, 1, &root_blk);
	put_dirent(block, &at, ROOT_INO, ".", 0);
	put_dirent(block, &at, ROOT_INO, "..", 0);
	put_dirent(block, &at, LOST_FOUND_INO, "lost+found", dir_end() - at);
	write_dir_block(ROOT_INO, root_blk, block);

	/* lost+found: 16 KiB (at most 12 blocks), for fsck to fill without allocating. */
	uint32_t n = 16384 / bs, lf[12];
	if (n > 12)
		n = 12;
	if (n < 1)
		n = 1;
	init_inode(LOST_FOUND_INO, 040700, 2, now);
	map_blocks(LOST_FOUND_INO, n, lf);
	for (uint32_t i = 0; i < n; i++) {
		memset(block, 0, bs);
		at = 0;
		if (i == 0) {
			put_dirent(block, &at, LOST_FOUND_INO, ".", 0);
			put_dirent(block, &at, ROOT_INO, "..", dir_end() - at);
		} else {
			put_dirent(block, &at, 0, "", dir_end());       /* (an empty entry, the whole block) */
		}
		write_dir_block(LOST_FOUND_INO, lf[i], block);
	}
	free(block);
}

/* -j: the journal, n blocks with a jbd2 superblock (empty: s_start 0). */
static void make_journal(uint32_t n, uint32_t now)
{
	uint32_t *data = malloc(n * sizeof(*data));
	init_inode(JOURNAL_INO, 0100600, 1, now);
	map_blocks(JOURNAL_INO, n, data);
	/* (One run, but for indirect blocks and other groups' metadata.) */
	for (uint32_t i = 0; i < n;) {
		uint32_t j = i + 1;
		while (j < n && data[j] == data[j - 1] + 1)
			j++;
		zero_blocks(data[i], j - i);
		i = j;
	}
	uint8_t *jsb = calloc(1, bs);
	uint32_t f[] = { JBD2_MAGIC, 4, 0, bs, n, 1, 1, 0 };   /* header, size, first, sequence */
	for (size_t i = 0; i < sizeof(f) / sizeof(f[0]); i++) {
		uint32_t be = __builtin_bswap32(f[i]);
		memcpy(jsb + 4 * i, &be, 4);
	}
	memcpy(jsb + 48, sb.uuid, 16);                          /* s_uuid */
	uint32_t one = __builtin_bswap32(1);
	memcpy(jsb + 64, &one, 4);                              /* s_nr_users */
	memcpy(jsb + 256, sb.uuid, 16);                         /* s_users[0] */
	write_block(data[0], jsb);
	free(jsb);
	free(data);

	sb.feature_compat |= COMPAT_HAS_JOURNAL;
	sb.journal_inum = JOURNAL_INO;
	/* A copy of the journal's block map, should its inode be lost. */
	memcpy(sb.jnl_blocks, inode(JOURNAL_INO)->block, 15 * 4);
	sb.jnl_blocks[16] = inode(JOURNAL_INO)->size_lo;
	sb.jnl_backup_type = 1;
}

/* The journal size Linux's mke2fs picks for a file system of n blocks. */
static uint32_t journal_size(uint64_t n)
{
	if (n < 2048)
		return 0;
	if (n < 32768)
		return 1024;
	if (n < 256 * 1024)
		return 4096;
	if (n < 512 * 1024)
		return 8192;
	if (n < 1024 * 1024)
		return 16384;
	if (n < 2048 * 1024)
		return 32768;
	if (n < 4096 * 1024)
		return 65536;
	return 131072;
}

/* ------------------------------------------------------------ main */

static bool has_file_system(void)
{
	uint8_t buf[2048];
	if (pread(fd, buf, sizeof(buf), 0) != sizeof(buf))
		return false;
	uint16_t magic;
	memcpy(&magic, buf + 1024 + 0x38, 2);
	if (magic == EXT2_MAGIC)
		return true;
	/* A FAT boot sector, or a partition table. */
	return buf[510] == 0x55 && buf[511] == 0xaa;
}

static void usage(void)
{
	fprintf(stderr, "usage: mkfs.ext2 [-Fjq] [-b block-size] [-i bytes-per-inode] [-I inode-size]\n"
			"                 [-L label] [-m reserved-percent] [-N inodes] [-t type]\n"
			"                 device [blocks]\n");
	exit(2);
}

int main(int argc, char **argv)
{
	int c;
	bool force = false, journal = false, ext4 = false;
	unsigned long ratio = 0, reserved_pct = 5;
	uint32_t inodes_wanted = 0;
	const char *label = "";

	while ((c = getopt(argc, argv, "FjqN:b:i:I:L:m:t:")) != -1) {
		switch (c) {
		case 'F': force = true; break;
		case 'j': journal = true; break;
		case 'q': quiet = true; break;
		case 'b': bs = atoi(optarg); break;
		case 'i': ratio = strtoul(optarg, NULL, 10); break;
		case 'I': inode_size = atoi(optarg); break;
		case 'N': inodes_wanted = strtoul(optarg, NULL, 10); break;
		case 'L': label = optarg; break;
		case 'm': reserved_pct = strtoul(optarg, NULL, 10); break;
		case 't':
			if (strcmp(optarg, "ext4") == 0)
				ext4 = journal = true;
			else if (strcmp(optarg, "ext3") == 0)
				journal = true;
			else if (strcmp(optarg, "ext2") != 0)
				die("%s: the type is ext2, ext3 or ext4", optarg);
			break;
		default: usage();
		}
	}
	if (optind == argc || argc - optind > 2)
		usage();
	device = argv[optind];
	if (bs && bs != 1024 && bs != 2048 && bs != 4096)
		die("the block size is 1024, 2048 or 4096");
	if (inode_size != 128 && inode_size != 256)
		die("the inode size is 128 or 256");
	if (ext4 && inode_size != 256)
		die("ext4's inodes are 256 bytes");
	if (reserved_pct > 50)
		die("at most 50%% reserved");

	fd = open(device, O_RDWR);
	if (fd < 0)
		die("%s: %s", device, strerror(errno));
	struct stat st;
	if (fstat(fd, &st) < 0)
		die("%s: %s", device, strerror(errno));
	/* A disk: ours alone to write while we do (not mounted, nor made twice). */
	if (S_ISBLK(st.st_mode) && (errno = -blk_claim_fd(fd)) != 0)
		die("%s: %s", device, errno == EBUSY ? "in use (mounted?)" : strerror(errno));
	uint64_t size = st.st_size;
	if (!bs)
		bs = size < 512ull << 20 ? 1024 : 4096;
	if (!ratio)
		ratio = size < 512ull << 20 ? 4096 : 16384;
	blocks = argc - optind == 2 ? strtoull(argv[optind + 1], NULL, 10) : size / bs;
	if (blocks * bs > size)
		die("%s holds only %llu blocks", device, (unsigned long long)(size / bs));
	if (blocks > 0xffffffffu)
		blocks = 0xffffffffu;           /* (no 64bit feature) */
	if (blocks < 64)
		die("%s is too small", device);
	if (!force && has_file_system())
		die("%s has a file system or partition table on it (-F to replace it)", device);
	first_data_block = bs == 1024;
	layout(ratio, inodes_wanted);

	csum_init();
	uint32_t now = time(NULL);
	memset(&sb, 0, sizeof(sb));
	sb.magic = EXT2_MAGIC;
	sb.rev_level = 1;
	sb.first_ino = FIRST_INO;
	sb.inode_size = inode_size;
	sb.blocks_count_lo = blocks;
	sb.r_blocks_count_lo = blocks * reserved_pct / 100;
	sb.first_data_block = first_data_block;
	sb.log_block_size = sb.log_cluster_size = __builtin_ctz(bs) - 10;
	sb.blocks_per_group = sb.clusters_per_group = bpg;
	sb.inodes_per_group = ipg;
	sb.inodes_count = ipg * ngroups_;
	sb.wtime = sb.lastcheck = sb.mkfs_time = now;
	sb.max_mnt_count = 0xffff;
	sb.state = STATE_VALID;
	sb.errors = 1;                          /* continue */
	sb.creator_os = 0;                      /* (Linux's layout) */
	sb.feature_incompat = INCOMPAT_FILETYPE;
	sb.feature_ro_compat = RO_COMPAT_SPARSE_SUPER | RO_COMPAT_LARGE_FILE | RO_COMPAT_GDT_CSUM;
	if (ext4) {
		sb.feature_incompat |= INCOMPAT_EXTENTS;
		sb.feature_ro_compat = RO_COMPAT_SPARSE_SUPER | RO_COMPAT_LARGE_FILE |
				       RO_COMPAT_HUGE_FILE | RO_COMPAT_DIR_NLINK |
				       RO_COMPAT_EXTRA_ISIZE | RO_COMPAT_METADATA_CSUM;
		sb.checksum_type = 1;           /* CRC32C */
	}
	if (inode_size > 128)
		sb.min_extra_isize = sb.want_extra_isize = 32;
	if (getrandom(sb.uuid, 16, 0) != 16 || getrandom(sb.hash_seed, 16, 0) != 16)
		die("no random numbers: %s", strerror(errno));
	sb.uuid[6] = (sb.uuid[6] & 0x0f) | 0x40;
	sb.uuid[8] = (sb.uuid[8] & 0x3f) | 0x80;
	sb.def_hash_version = 1;                /* half MD4, for directory indexes */
	strncpy(sb.volume_name, label, sizeof(sb.volume_name));
	metadata_csum = ext4;
	csum_seed = crc32c(~0u, sb.uuid, 16);

	/* The allocations: directories, then the journal. */
	alloc_start = alloc_next = group_start(0) + overhead(0);
	itable0 = calloc(itb, bs);
	if (!itable0)
		die("out of memory");
	make_dirs(now);
	uint32_t jblocks = journal ? journal_size(blocks) : 0;
	if (journal && !jblocks)
		die("too small for a journal");
	if (jblocks)
		make_journal(jblocks, now);

	/* The groups: descriptors, bitmaps, and counts. */
	struct ext2_gd *gd = calloc(ngroups_, sizeof(*gd));
	uint8_t *bitmap = malloc(bs);
	uint64_t free_blocks = 0;
	for (uint32_t g = 0; g < ngroups_; g++) {
		uint64_t start = group_start(g);
		uint32_t n = group_blocks(g), used = 0;
		memset(bitmap, 0, bs);
		for (uint32_t i = 0; i < 8 * bs; i++) {
			if (i >= n || is_metadata(start + i) || allocated(start + i)) {
				bitmap[i / 8] |= 1 << (i % 8);
				if (i < n)
					used++;
			}
		}
		write_block(block_bitmap(g), bitmap);
		if (metadata_csum)
			gd[g].block_bitmap_csum = crc32c(csum_seed, bitmap, bpg / 8);
		/* The inode bitmap: group 0's first inodes; the padding past ipg. */
		memset(bitmap, 0, bs);
		uint32_t inodes_used = g == 0 ? FIRST_INO : 0;
		for (uint32_t i = 0; i < 8 * bs; i++)
			if (i < inodes_used || i >= ipg)
				bitmap[i / 8] |= 1 << (i % 8);
		write_block(inode_bitmap(g), bitmap);
		if (metadata_csum)
			gd[g].inode_bitmap_csum = crc32c(csum_seed, bitmap, ipg / 8);

		gd[g].block_bitmap = block_bitmap(g);
		gd[g].inode_bitmap = inode_bitmap(g);
		gd[g].inode_table = inode_table(g);
		gd[g].free_blocks = n - used;
		gd[g].free_inodes = ipg - inodes_used;
		gd[g].used_dirs = g == 0 ? 2 : 0;
		gd[g].itable_unused = ipg - inodes_used;
		gd[g].flags = g == 0 ? 0 : BG_INODE_UNINIT;
		free_blocks += n - used;
	}
	sb.free_blocks_lo = free_blocks;
	sb.free_inodes = sb.inodes_count - FIRST_INO;
	for (uint32_t g = 0; g < ngroups_; g++)
		gd[g].checksum = gd_csum(g, &gd[g]);

	/* Group 0's inode table, then the superblock and descriptors in their groups. */
	for (uint32_t ino = 1; ino < FIRST_INO + 1; ino++)
		if (inode(ino)->mode)
			inode_csum_set(ino, inode(ino));
	write_at(inode_table(0) * bs, itable0, (size_t)itb * bs);
	uint8_t *gdt = calloc(gdt_blocks, bs);
	for (uint32_t g = 0; g < ngroups_; g++)
		memcpy(gdt + g * desc_size, &gd[g], desc_size);  /* (32 bytes on disk) */
	for (uint32_t g = ngroups_; g-- > 0;) {
		if (!has_super(g))
			continue;
		sb.block_group_nr = g;
		if (metadata_csum)
			sb.checksum = super_csum(&sb);
		/* (The primary superblock is at byte 1024, whatever the block size.) */
		write_at(g == 0 ? 1024 : group_start(g) * bs, &sb, sizeof(sb));
		write_at((group_start(g) + 1) * bs, gdt, (size_t)gdt_blocks * bs);
	}
	if (fsync(fd) < 0 && errno != EINVAL && errno != ENOSYS)
		die("%s: %s", device, strerror(errno));
	if (!quiet)
		printf("%s: %s, %llu blocks of %u bytes, %u inodes, %u groups\n", device,
		       ext4 ? "ext4" : jblocks ? "ext3" : "ext2", (unsigned long long)blocks, bs,
		       sb.inodes_count, ngroups_);
	return 0;
}
