/*
 * devfs: the devices that are files, mounted at /dev.
 *
 *   null      reads nothing (end of file), takes and drops every write
 *   zero      reads zeros, takes and drops every write
 *   full      reads zeros, refuses every write (ENOSPC)
 *   random    random bytes (getrandom), takes and drops every write
 *   urandom   the same
 *   tty       a stand-in, until a session binds its terminal over it
 *             (see auth_session in <inix/auth.h>): I/O fails with ENXIO
 *   dri/      an empty directory, where init mounts the graphics
 *             driver's devices (card0: share/doc/drivers.md, 17.9)
 *   input/    another, for the input devices (event0...: evdev(4))
 *   snd/      another, for the sound card's (controlC0, pcmC0D0p: hda)
 *
 * /dev/tty is each session's own because each login has a namespace of
 * its own (share/doc/namespaces.md): login mounts its terminal there,
 * as Plan 9 has each window's /dev/cons.  Outside a session (the
 * servers, sudo's commands) it is this stand-in, as a process without
 * a controlling terminal finds on Unix.
 *
 * The devices are character devices, mode 0666, belonging to root.
 * There is nothing to create, remove or keep, so the server is a fixed
 * table.
 */
#include <dirent.h>
#include <errno.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <inix/fs.h>

enum kind { K_DIR, K_NULL, K_ZERO, K_FULL, K_RANDOM, K_TTY, K_MOUNT };

struct fs_node {
	const char *name;
	enum kind kind;
};

static struct fs_node root = { "", K_DIR };
static struct fs_node devices[] = {
	{ "null", K_NULL }, { "zero", K_ZERO }, { "full", K_FULL },
	{ "random", K_RANDOM }, { "urandom", K_RANDOM }, { "tty", K_TTY },
	{ "dri", K_MOUNT }, { "input", K_MOUNT }, { "snd", K_MOUNT },
};
#define NDEVICES (sizeof(devices) / sizeof(devices[0]))

static int d_lookup(const char *path, struct fs_node **node)
{
	if (!*path) {
		*node = &root;
		return 0;
	}
	for (size_t i = 0; i < NDEVICES; i++) {
		if (strcmp(path, devices[i].name) == 0) {
			*node = &devices[i];
			return 0;
		}
	}
	return -ENOENT;
}

/* The inode number: 1 for the directory, then by place in the table. */
static ino_t ino(const struct fs_node *n)
{
	return n == &root ? 1 : 2 + (ino_t)(n - devices);
}

static bool is_dir(const struct fs_node *n)
{
	return n->kind == K_DIR || n->kind == K_MOUNT;
}

static int d_stat(struct fs_node *n, struct stat *st)
{
	*st = (struct stat){
		.st_ino = ino(n), .st_nlink = is_dir(n) ? 2 : 1, .st_blksize = 4096,
		.st_mode = is_dir(n) ? S_IFDIR | 0755 : S_IFCHR | 0666,
	};
	return 0;
}

static ssize_t d_read(struct fs_node *n, off_t off, void *buf, size_t len)
{
	(void)off;
	switch (n->kind) {
	case K_DIR:
	case K_MOUNT:
		return -EISDIR;
	case K_NULL:
		return 0;
	case K_ZERO:
	case K_FULL:
		memset(buf, 0, len);
		return len;
	case K_RANDOM:
		return getrandom(buf, len, 0) < 0 ? -EIO : (ssize_t)len;
	case K_TTY:
	default:
		return -ENXIO;
	}
}

static ssize_t d_write(struct fs_node *n, off_t off, const void *buf, size_t len)
{
	(void)off, (void)buf;
	switch (n->kind) {
	case K_FULL:
		return -ENOSPC;
	case K_TTY:
		return -ENXIO;
	default:
		return len;
	}
}

/* Opening for writing truncates (> /dev/null): there is nothing to cut. */
static int d_truncate(struct fs_node *n, off_t len)
{
	(void)n, (void)len;
	return 0;
}

static int d_readdir(struct fs_node *n, uint64_t *cookie, struct fs_dirbuf *b)
{
	if (n->kind == K_MOUNT)
		return 0;                       /* (empty) */
	if (n != &root)
		return -ENOTDIR;
	for (; *cookie < NDEVICES; (*cookie)++) {
		const struct fs_node *d = &devices[*cookie];
		if (!fs_dirbuf_add(b, ino(d), is_dir(d) ? DT_DIR : DT_CHR, d->name, strlen(d->name)))
			break;
	}
	return 0;
}

static int d_sync(void)
{
	return 0;                       /* (nothing is kept) */
}

static const struct fs_ops devfs_ops = {
	.lookup = d_lookup,
	.stat = d_stat,
	.read = d_read,
	.write = d_write,
	.truncate = d_truncate,
	.readdir = d_readdir,
	.sync = d_sync,
};

int main(void)
{
	fs_serve(&devfs_ops);
}
