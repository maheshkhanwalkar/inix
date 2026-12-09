/*
 * Path based calls: they go to the VFS server (found through the name
 * service), which forwards them to the file system holding the path.
 * Relative paths are resolved here against the working directory.
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include "../gen/fd.h"

int __vfs_handle(void)
{
	static int vfs;
	if (!vfs) {
		int h = ns_lookup("vfs", 1);
		if (h < 0)
			return h;
		vfs = h;
	}
	return vfs;
}

/*
 * Make path absolute and canonical: no ".", "..", or repeated slashes.
 * Returns 0 or -ENAMETOOLONG.
 */
int __abspath(const char *path, char *out)
{
	char tmp[PATH_MAX];
	size_t len = 0;

	if (path[0] != '/') {
		if (snprintf(tmp, sizeof(tmp), "%s/%s", __cwd, path) >= (int)sizeof(tmp))
			return -ENAMETOOLONG;
		path = tmp;
	}
	out[0] = '/';
	len = 1;
	while (*path) {
		while (*path == '/')
			path++;
		const char *end = path;
		while (*end && *end != '/')
			end++;
		size_t n = end - path;
		if (n == 0 || (n == 1 && path[0] == '.')) {
			/* nothing */
		} else if (n == 2 && path[0] == '.' && path[1] == '.') {
			while (len > 1 && out[len - 1] != '/')
				len--;
			if (len > 1)
				len--;      /* the slash before the removed component */
		} else {
			if (len + (len > 1) + n >= PATH_MAX)
				return -ENAMETOOLONG;
			if (len > 1)
				out[len++] = '/';
			memcpy(out + len, path, n);
			len += n;
		}
		path = end;
	}
	out[len] = '\0';
	return 0;
}

/* A VFS request about a path; returns w[0] of the reply. */
static long vfs_call(uint32_t label, const char *path, uint64_t w0, uint64_t w1,
		     struct ipc_msg *m)
{
	char abs[PATH_MAX];
	int vfs = __vfs_handle();
	long r;

	if (vfs < 0)
		return vfs;
	if ((r = __abspath(path, abs)) < 0)
		return r;
	*m = (struct ipc_msg){ .tag = label, .w = { w0, w1 }, .sbuf = abs, .slen = strlen(abs) };
	return ipc_rpc(vfs, m);
}

static mode_t cmask = 022;

mode_t umask(mode_t mask)
{
	mode_t old = cmask;
	cmask = mask & 0777;
	return old;
}

int open(const char *path, int flags, ...)
{
	struct ipc_msg m;
	mode_t mode = 0;

	if (flags & O_CREAT) {
		va_list ap;
		va_start(ap, flags);
		mode = va_arg(ap, int) & ~cmask;
		va_end(ap);
	}
	long r = vfs_call(VFS_OPEN, path, flags, mode, &m);
	if (r < 0)
		return __seterr(r);
	struct ofile *of = __ofile_new(OF_FILE, m.w[3], flags & ~O_CREAT & ~O_EXCL & ~O_TRUNC);
	int fd = of ? __fd_install(of, 0) : -ENOMEM;
	if (fd < 0) {
		struct ipc_msg c = { .tag = FILE_CLOSE };
		ipc_call(m.w[3], &c);
		sys_handle_close(m.w[3]);
		free(of);
	}
	return __seterr(fd);
}

/* Asked of the VFS by path, so it needs no permission to read the file. */
static int do_stat(uint32_t label, const char *path, void *st, size_t size)
{
	struct ipc_msg m;
	char abs[PATH_MAX];
	int vfs = __vfs_handle();
	long r;

	if (vfs < 0)
		return __seterr(vfs);
	if ((r = __abspath(path, abs)) < 0)
		return __seterr(r);
	m = (struct ipc_msg){ .tag = label, .sbuf = abs, .slen = strlen(abs),
			      .rbuf = st, .rmax = size };
	r = ipc_rpc(vfs, &m);
	if (r == 0 && m.rlen != size)
		r = -EIO;
	return __seterr(r);
}

int stat(const char *path, struct stat *st)
{
	return do_stat(VFS_STAT, path, st, sizeof(*st));
}

/* Of the file system holding path. */
int statvfs(const char *path, struct statvfs *sv)
{
	return do_stat(VFS_STATFS, path, sv, sizeof(*sv));
}

/* A symbolic link itself, not what it leads to. */
int lstat(const char *path, struct stat *st)
{
	return do_stat(VFS_LSTAT, path, st, sizeof(*st));
}

/* A link's target, not terminated; returns its length (at most n). */
ssize_t readlink(const char *path, char *buf, size_t n)
{
	struct ipc_msg m;
	char abs[PATH_MAX];
	int vfs = __vfs_handle();
	long r;

	if (vfs < 0)
		return __seterr(vfs);
	if ((r = __abspath(path, abs)) < 0)
		return __seterr(r);
	m = (struct ipc_msg){ .tag = VFS_READLINK, .sbuf = abs, .slen = strlen(abs),
			      .rbuf = buf, .rmax = n };
	r = ipc_rpc(vfs, &m);
	return r < 0 ? __seterr(r) : (ssize_t)m.rlen;
}

int chmod(const char *path, mode_t mode)
{
	struct ipc_msg m;
	return __seterr(vfs_call(VFS_CHMOD, path, 0, mode, &m));
}

int chown(const char *path, uid_t uid, gid_t gid)
{
	struct ipc_msg m;
	return __seterr(vfs_call(VFS_CHOWN, path, uid, gid, &m));
}

/*
 * Check permissions from the file's mode and our credentials (there is
 * no set-user-id, so real and effective are the same).  Root may do
 * anything except execute a file without any execute bit.
 */
int access(const char *path, int mode)
{
	struct stat st;
	struct ucred cr;
	unsigned bits;

	if (stat(path, &st) < 0)
		return -1;
	sys_getcred(&cr);
	if (cr.uid == 0) {
		bits = S_ISDIR(st.st_mode) || (st.st_mode & 0111) ? 7 : 6;
	} else if (cr.uid == st.st_uid) {
		bits = st.st_mode >> 6;
	} else {
		bits = st.st_mode;
		for (uint32_t i = 0; i <= cr.ngroups; i++)
			if ((i == cr.ngroups ? cr.gid : cr.groups[i]) == st.st_gid)
				bits = st.st_mode >> 3;
	}
	return (bits & mode & 7) == (unsigned)(mode & 7) ? 0 : __seterr(-EACCES);
}

int mkdir(const char *path, mode_t mode)
{
	struct ipc_msg m;
	return __seterr(vfs_call(VFS_MKDIR, path, 0, mode & ~cmask, &m));
}

int rmdir(const char *path)
{
	struct ipc_msg m;
	return __seterr(vfs_call(VFS_RMDIR, path, 0, 0, &m));
}

int unlink(const char *path)
{
	struct ipc_msg m;
	return __seterr(vfs_call(VFS_UNLINK, path, 0, 0, &m));
}

int remove(const char *path)
{
	struct stat st;
	if (stat(path, &st) == 0 && S_ISDIR(st.st_mode))
		return rmdir(path);
	return unlink(path);
}

/* A request with two strings: a path and b (a path too, unless a symlink's target). */
static int two_strings(uint32_t label, const char *a, const char *b, bool b_is_path)
{
	char buf[2 * PATH_MAX];
	long r;
	int vfs = __vfs_handle();

	if (vfs < 0)
		return __seterr(vfs);
	if ((r = __abspath(a, buf)) < 0)
		return __seterr(r);
	size_t len = strlen(buf) + 1;
	if (b_is_path)
		r = __abspath(b, buf + len);
	else if (strlcpy(buf + len, b, PATH_MAX) >= PATH_MAX)
		r = -ENAMETOOLONG;
	if (r < 0)
		return __seterr(r);
	len += strlen(buf + len);
	struct ipc_msg m = { .tag = label, .sbuf = buf, .slen = len };
	return __seterr(ipc_rpc(vfs, &m));
}

int rename(const char *from, const char *to)
{
	return two_strings(VFS_RENAME, from, to, true);
}

int link(const char *old, const char *new)
{
	return two_strings(VFS_LINK, old, new, true);
}

/* The target is kept as it is given: a relative one is from the link's directory. */
int symlink(const char *target, const char *path)
{
	return two_strings(VFS_SYMLINK, path, target, false);
}

int mount_bind(const char *path, const char *dir)
{
	return two_strings(VFS_BIND, path, dir, true);
}

int mount(const char *path, int fs, const char *what)
{
	char buf[2 * PATH_MAX];
	long r;
	int vfs = __vfs_handle();

	if (vfs < 0)
		return __seterr(vfs);
	if ((r = __abspath(path, buf)) < 0)
		return __seterr(r);
	size_t len = strlen(buf) + 1;
	len += strlcpy(buf + len, what ? what : "", sizeof(buf) - len);
	if (len >= sizeof(buf))
		return __seterr(-ENAMETOOLONG);
	struct ipc_msg m = { .tag = VFS_MOUNT | IPC_TAG_HANDLE, .w = { 0, 0, 0, fs },
			     .sbuf = buf, .slen = len };
	return __seterr(ipc_rpc(vfs, &m));
}

int getmount(int i, char *path, size_t pathlen, char *what, size_t whatlen)
{
	char buf[2 * PATH_MAX];
	int vfs = __vfs_handle();

	if (vfs < 0)
		return __seterr(vfs);
	struct ipc_msg m = { .tag = VFS_MOUNTS, .w = { i }, .rbuf = buf, .rmax = sizeof(buf) - 1 };
	long r = ipc_rpc(vfs, &m);
	if (r < 0)
		return __seterr(r);
	buf[m.rlen] = '\0';
	strlcpy(path, buf, pathlen);
	strlcpy(what, buf + strlen(buf) + 1 <= buf + m.rlen ? buf + strlen(buf) + 1 : "", whatlen);
	return 0;
}

int unmount(const char *path)
{
	struct ipc_msg m;
	return __seterr(vfs_call(VFS_UNMOUNT, path, 0, 0, &m));
}

int chdir(const char *path)
{
	char abs[PATH_MAX];
	struct stat st;
	long r = __abspath(path, abs);

	if (r < 0)
		return __seterr(r);
	if (stat(abs, &st) < 0)
		return -1;
	if (!S_ISDIR(st.st_mode))
		return __seterr(-ENOTDIR);
	strlcpy(__cwd, abs, PATH_MAX);
	return 0;
}

char *getcwd(char *buf, size_t size)
{
	if (strlcpy(buf, __cwd, size) >= size) {
		errno = ERANGE;
		return NULL;
	}
	return buf;
}
