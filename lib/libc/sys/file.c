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
	r = ipc_call(vfs, m);
	return r < 0 ? r : (long)m->w[0];
}

int open(const char *path, int flags, ...)
{
	struct ipc_msg m;
	mode_t mode = 0;

	if (flags & O_CREAT) {
		va_list ap;
		va_start(ap, flags);
		mode = va_arg(ap, int);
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

int stat(const char *path, struct stat *st)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	int r = fstat(fd, st);
	close(fd);
	return r;
}

int lstat(const char *path, struct stat *st)
{
	return stat(path, st);
}

int mkdir(const char *path, mode_t mode)
{
	struct ipc_msg m;
	return __seterr(vfs_call(VFS_MKDIR, path, 0, mode, &m));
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

int rename(const char *from, const char *to)
{
	char buf[2 * PATH_MAX];
	long r;

	if ((r = __abspath(from, buf)) < 0 ||
	    (r = __abspath(to, buf + strlen(buf) + 1)) < 0)
		return __seterr(r);
	int vfs = __vfs_handle();
	if (vfs < 0)
		return __seterr(vfs);
	size_t len = strlen(buf) + 1 + strlen(buf + strlen(buf) + 1);
	struct ipc_msg m = { .tag = VFS_RENAME, .sbuf = buf, .slen = len };
	r = ipc_call(vfs, &m);
	return __seterr(r < 0 ? r : (long)m.w[0]);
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
	r = ipc_call(vfs, &m);
	return __seterr(r < 0 ? r : (long)m.w[0]);
}

int getmount(int i, char *path, size_t pathlen, char *what, size_t whatlen)
{
	char buf[2 * PATH_MAX];
	int vfs = __vfs_handle();

	if (vfs < 0)
		return __seterr(vfs);
	struct ipc_msg m = { .tag = VFS_MOUNTS, .w = { i }, .rbuf = buf, .rmax = sizeof(buf) - 1 };
	long r = ipc_call(vfs, &m);
	if (r == 0)
		r = m.w[0];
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
