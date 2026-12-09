/*
 * tarfs: the initrd (a ustar archive) as a read-only file system.
 *
 * At start-up the archive is indexed into a tree of nodes; file data is
 * read straight from the archive, which stays mapped.  Directories that
 * appear only as path prefixes are created implicitly.  Symbolic links
 * are kept (their target is in the header); hard links are not.
 *
 * init gives us the initrd as a device resource ("initrd"): the kernel
 * maps that memory, read-only, for whoever holds it.
 */
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inix/fs.h>
#include <inix/spawn.h>
#include <inix/sys.h>

struct fs_node {
	char *name;
	mode_t mode;
	size_t size;
	const char *data;
	time_t mtime;
	ino_t ino;
	struct fs_node *parent;
	struct fs_node **children;  /* directories */
	size_t nchildren, cap;
};

static struct fs_node root = { .name = "", .mode = S_IFDIR | 0755, .ino = 1 };
static ino_t next_ino = 2;
static size_t archive_size;

static unsigned long octal(const char *s, size_t n)
{
	unsigned long v = 0;
	for (size_t i = 0; i < n && s[i] >= '0' && s[i] <= '7'; i++)
		v = v * 8 + (s[i] - '0');
	return v;
}

static struct fs_node *child(struct fs_node *dir, const char *name, size_t len)
{
	for (size_t i = 0; i < dir->nchildren; i++)
		if (strlen(dir->children[i]->name) == len &&
		    memcmp(dir->children[i]->name, name, len) == 0)
			return dir->children[i];
	return NULL;
}

static struct fs_node *add_child(struct fs_node *dir, const char *name, size_t len, mode_t mode)
{
	struct fs_node *n = calloc(1, sizeof(*n));
	if (!n || !(n->name = strndup(name, len)))
		return NULL;
	if (dir->nchildren == dir->cap) {
		size_t cap = dir->cap ? dir->cap * 2 : 8;
		struct fs_node **c = realloc(dir->children, cap * sizeof(*c));
		if (!c)
			return NULL;
		dir->children = c;
		dir->cap = cap;
	}
	n->mode = mode;
	n->parent = dir;
	n->ino = next_ino++;
	dir->children[dir->nchildren++] = n;
	return n;
}

/* Find (or, if 'create', make) the node for a path; directories are implicit. */
static struct fs_node *walk(const char *path, bool create, mode_t leaf_mode)
{
	struct fs_node *n = &root;
	while (*path) {
		while (*path == '/')
			path++;
		if (!*path)
			break;
		size_t len = strcspn(path, "/");
		bool last = path[len] == '\0' || path[len + strspn(path + len, "/")] == '\0';
		struct fs_node *c = child(n, path, len);
		if (!c) {
			if (!create || !(c = add_child(n, path, len, last ? leaf_mode : S_IFDIR | 0755)))
				return NULL;
		}
		if (!last && !S_ISDIR(c->mode))
			return NULL;
		n = c;
		path += len;
	}
	return n;
}

static void index_archive(const char *p, size_t size)
{
	const char *end = p + size;

	while (p + 512 <= end && p[0]) {
		char name[256 + 1];
		size_t len = octal(p + 124, 12);
		char type = p[156];

		/* ustar splits long names into a prefix and a name. */
		if (memcmp(p + 257, "ustar", 5) == 0 && p[345])
			snprintf(name, sizeof(name), "%.155s/%.100s", p + 345, p);
		else
			snprintf(name, sizeof(name), "%.100s", p);

		const char *path = name;
		while (path[0] == '.' && (path[1] == '/' || path[1] == '\0'))
			path += path[1] ? 2 : 1;
		mode_t perm = octal(p + 100, 8) & 07777;
		struct fs_node *n = NULL;
		if (type == '5')
			n = walk(path, true, S_IFDIR | perm);
		else if (type == '0' || type == '\0')
			n = walk(path, true, S_IFREG | perm);
		else if (type == '2')
			n = walk(path, true, S_IFLNK | perm);
		if (n) {
			n->mode = (n->mode & S_IFMT) | (S_ISLNK(n->mode) ? 0777 : perm);
			n->mtime = octal(p + 136, 12);
			if (S_ISREG(n->mode)) {
				n->data = p + 512;
				n->size = p + 512 + len <= end ? len : 0;
			} else if (S_ISLNK(n->mode)) {
				n->data = p + 157;      /* the link's target */
				n->size = strnlen(n->data, 100);
			}
		}
		p += 512 + ((len + 511) & ~(size_t)511);
	}
}

static int t_lookup(const char *path, struct fs_node **node)
{
	*node = walk(path, false, 0);
	return *node ? 0 : -ENOENT;
}

static int t_stat(struct fs_node *n, struct stat *st)
{
	*st = (struct stat){
		.st_ino = n->ino, .st_mode = n->mode, .st_nlink = 1, .st_size = n->size,
		.st_blksize = 512, .st_blocks = (n->size + 511) / 512,
		.st_atime = n->mtime, .st_mtime = n->mtime, .st_ctime = n->mtime,
	};
	return 0;
}

static ssize_t t_read(struct fs_node *n, off_t off, void *buf, size_t len)
{
	if (S_ISDIR(n->mode))
		return -EISDIR;
	if (off < 0 || (size_t)off >= n->size)
		return 0;
	if (len > n->size - off)
		len = n->size - off;
	memcpy(buf, n->data + off, len);
	return len;
}

static int t_readdir(struct fs_node *n, uint64_t *cookie, struct fs_dirbuf *b)
{
	if (!S_ISDIR(n->mode))
		return -ENOTDIR;
	for (; *cookie < n->nchildren; (*cookie)++) {
		struct fs_node *c = n->children[*cookie];
		unsigned type = S_ISDIR(c->mode) ? DT_DIR : S_ISLNK(c->mode) ? DT_LNK : DT_REG;
		if (!fs_dirbuf_add(b, c->ino, type,
				   c->name, strlen(c->name)))
			break;
	}
	return 0;
}

/* The archive's size, all used. */
static int t_statfs(struct statvfs *sv)
{
	sv->f_bsize = sv->f_frsize = 512;
	sv->f_blocks = (archive_size + 511) / 512;
	sv->f_files = next_ino - 1;
	return 0;
}

static const struct fs_ops tarfs_ops = {
	.lookup = t_lookup,
	.stat = t_stat,
	.read = t_read,
	.readdir = t_readdir,
	.statfs = t_statfs,
};

int main(void)
{
	int initrd = startup_handle("initrd");
	struct devres_info di;
	if (sys_devres_info(initrd, &di) < 0)
		return 1;
	uint64_t off = di.base & 0xfff;
	long va = sys_vm_map_phys(initrd, di.base - off, di.size + off, MAP_CACHED);
	if (va < 0)
		return 1;
	archive_size = di.size;
	index_archive((const char *)va + off, di.size);
	fs_serve(&tarfs_ops);
}
