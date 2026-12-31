/*
 * Claiming block devices (BLK_CLAIM, <inix/proto.h>), for whoever
 * writes a file system: file system servers, mkfs, fsck.  And what file
 * system is on one, from its superblock, for mount, fsck and lsblk.
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>

int blk_claim(int handle)
{
	struct ipc_msg m = { .tag = BLK_CLAIM };
	long r = ipc_rpc(handle, &m);
	if (r < 0)
		return r;
	return m.tag & IPC_TAG_HANDLE ? (int)m.w[3] : -EIO;
}

int blk_rescan_fd(int fd)
{
	int h = fd_handle(fd);
	if (h < 0)
		return -ENOTTY;
	struct ipc_msg m = { .tag = BLK_RESCAN };
	long r = ipc_rpc(h, &m);
	return r == -EINVAL || r == -ENOSYS || r == -EBADF ? -ENOTTY : r;
}

int blk_claim_fd(int fd)
{
	int h = fd_handle(fd), flags = fcntl(fd, F_GETFL);
	if (h < 0 || flags < 0)
		return h < 0 ? h : -errno;
	int c = blk_claim(h);
	if (c < 0)
		return c;
	int nfd = handle_open(c, flags & O_ACCMODE);
	if (nfd < 0) {
		sys_handle_close(c);
		return nfd;
	}
	int r = dup2(nfd, fd) < 0 ? -errno : 0;
	close(nfd);
	return r;
}

/* ------------------------------------------------------------ probing */

static uint16_t le16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t le32(const uint8_t *p) { return le16(p) | (uint32_t)le16(p + 2) << 16; }

/* A label from a superblock's n bytes: up to the first '\0', without trailing spaces. */
static void label(char *out, size_t size, const uint8_t *p, size_t n)
{
	size_t len = strnlen((const char *)p, n);
	while (len > 0 && p[len - 1] == ' ')
		len--;
	if (len >= size)
		len = size - 1;
	memcpy(out, p, len);
	out[len] = '\0';
}

/* ext2, ext3 and ext4: the superblock, at 1024. */
static bool probe_ext2(const uint8_t *b, struct blk_fs *fs)
{
	const uint8_t *sb = b + 1024, *u = sb + 104;
	if (le16(sb + 56) != 0xef53)
		return false;
	strcpy(fs->type, "ext2fs");
	label(fs->label, sizeof(fs->label), sb + 120, 16);
	snprintf(fs->uuid, sizeof(fs->uuid),
		 "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
		 u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11],
		 u[12], u[13], u[14], u[15]);
	fs->errors = le16(sb + 58) & 2;         /* (state: EXT2_ERROR_FS) */
	return true;
}

/*
 * FAT: the boot sector's BIOS parameter block, with the extended boot
 * signature (0x29) for the id and label (FAT32's further on), and
 * FAT[1]'s "no errors" bit (FAT16 and FAT32; fsck.fat clears it while
 * errors are left).
 */
static bool probe_fat(int fd, const uint8_t *b, struct blk_fs *fs)
{
	unsigned bps = le16(b + 11), spc = b[13];
	if (le16(b + 510) != 0xaa55 || (bps != 512 && bps != 1024 && bps != 2048 &&
	    bps != 4096) || spc == 0 || (spc & (spc - 1)) || le16(b + 14) == 0 || b[16] == 0)
		return false;
	bool fat32 = le16(b + 22) == 0;
	const uint8_t *ext = b + (fat32 ? 64 : 36);
	if (memcmp(ext + 18, "FAT", 3) != 0)
		return false;
	strcpy(fs->type, "msdosfs");
	if (ext[2] == 0x29) {
		uint32_t id = le32(ext + 3);
		snprintf(fs->uuid, sizeof(fs->uuid), "%04X-%04X", id >> 16, id & 0xffff);
		label(fs->label, sizeof(fs->label), ext + 7, 11);
		if (strcmp(fs->label, "NO NAME") == 0)
			fs->label[0] = '\0';
	}
	/* (FAT12 or FAT16: the count of clusters says; FAT12's has no bits.) */
	uint32_t sectors = le16(b + 19) ? le16(b + 19) : le32(b + 32);
	uint32_t fat_sectors = fat32 ? le32(b + 36) : le16(b + 22);
	uint32_t root_sectors = (le16(b + 17) * 32 + bps - 1) / bps;
	uint32_t meta = le16(b + 14) + b[16] * fat_sectors + root_sectors;
	uint32_t clusters = sectors > meta ? (sectors - meta) / spc : 0;
	uint8_t fat1[8];
	if (clusters >= 4085 && pread(fd, fat1, 8, (off_t)le16(b + 14) * bps) == 8)
		fs->errors = fat32 ? !(le32(fat1 + 4) & 0x04000000) : !(le16(fat1 + 2) & 0x4000);
	return true;
}

int blk_probe(const char *dev, struct blk_fs *fs)
{
	char path[PATH_MAX];
	uint8_t b[2048];

	memset(fs, 0, sizeof(*fs));
	if (strncmp(dev, "/srv/", 5) == 0)
		dev += 5;
	snprintf(path, sizeof(path), "/srv/%s", dev);
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	int r = pread(fd, b, sizeof(b), 0) == sizeof(b) &&
		(probe_ext2(b, fs) || probe_fat(fd, b, fs)) ? 0 : -EINVAL;
	close(fd);
	return r;
}

int blk_find(const char *spec, char *dev, size_t len)
{
	const char *want = NULL;
	bool by_label = strncmp(spec, "LABEL=", 6) == 0;
	char name[64];
	struct blk_fs fs;

	if (by_label)
		want = spec + 6;
	else if (strncmp(spec, "UUID=", 5) == 0)
		want = spec + 5;
	else {
		if (strncmp(spec, "/srv/", 5) == 0)
			spec += 5;
		snprintf(name, sizeof(name), "/srv/%s", spec);
		if (strncmp(spec, "blk/", 4) != 0 || access(name, F_OK) < 0)
			return -ENOENT;
		snprintf(dev, len, "%s", spec);
		return 0;
	}
	for (int i = 0; ns_list(i, name, sizeof(name)) == 0; i++) {
		if (strncmp(name, "blk/", 4) != 0 || blk_probe(name, &fs) < 0)
			continue;
		if (by_label ? strcmp(fs.label, want) == 0 : strcasecmp(fs.uuid, want) == 0) {
			snprintf(dev, len, "%s", name);
			return 0;
		}
	}
	return -ENOENT;
}
