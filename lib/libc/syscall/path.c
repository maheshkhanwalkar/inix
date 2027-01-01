/*
 * Calls on paths: they go to the VFS server, through our namespace
 * handle (see vfs_handle), which forwards them to the file system
 * holding the path.
 * The VFS takes absolute paths, so relative ones are made absolute
 * here, against the working directory or, for the *at calls, the path
 * the directory descriptor was opened as.
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include "fd.h"
#include "lx.h"
#include "../inix/libc.h"

char __cwd[PATH_MAX] = "/";
static mode_t cmask = 022;

/* Our handle to the VFS, which is our namespace (our parent's, to start with). */
int vfs_handle(void)
{
	return __ns_handle ? __ns_handle : -ENOENT;
}

/* A new namespace made by a request on ours, or -1 with errno. */
static int ns_make(uint32_t label, const void *paths, size_t len)
{
	int vfs = vfs_handle();
	if (vfs < 0)
		return __seterr(vfs);
	struct ipc_msg m = { .tag = label, .sbuf = paths, .slen = len };
	long r = ipc_rpc(vfs, &m);
	if (r < 0)
		return __seterr(r);
	return (m.tag & IPC_TAG_HANDLE) ? (int)m.w[3] : __seterr(-EPROTO);
}

int ns_fork(void)
{
	return ns_make(VFS_NS_FORK, NULL, 0);
}

int ns_new(const char *const paths[])
{
	char buf[4 * PATH_MAX];
	size_t len = 0;

	for (int i = 0; paths[i]; i++) {
		char abs[PATH_MAX];
		long r = abspath(AT_FDCWD, paths[i], abs);
		if (r < 0)
			return __seterr(r);
		size_t n = strlen(abs) + 1;
		if (n > sizeof(buf) - len)
			return __seterr(-E2BIG);
		memcpy(buf + len, abs, n);
		len += n;
	}
	return ns_make(VFS_NS_NEW, buf, len);
}

int ns_dup(void)
{
	int vfs = vfs_handle();
	return __seterr(vfs < 0 ? vfs : sys_handle_dup(vfs, 0));
}

int ns_set(int handle)
{
	if (handle <= 0)
		return __seterr(-EBADF);
	int old = __ns_handle;
	__ns_handle = handle;
	sys_proc_setns(handle);         /* (for /proc/N/ns) */
	if (old)
		sys_handle_close(old);
	return 0;
}

/*
 * Make path absolute, from the directory dirfd (AT_FDCWD: the working
 * one), and canonical: no ".", "..", or repeated slashes.  ".." is
 * taken here, so after a symbolic link to a directory it goes back
 * where the path came from, as in a shell.
 */
long abspath(int dirfd, const char *path, char *out)
{
	char tmp[PATH_MAX];
	size_t len = 0;

	if (!*path)
		return -ENOENT;
	if (path[0] != '/') {
		const char *base = __cwd;
		struct ofile *of = NULL;
		if (dirfd != AT_FDCWD) {
			if (!(of = fd_get(dirfd)))
				return -EBADF;
			if (!of->path) {
				of_put(of);
				return -ENOTDIR;
			}
			base = of->path;
		}
		size_t n = strlen(base);
		bool fits = n + 1 + strlen(path) < sizeof(tmp);
		if (fits) {
			memcpy(tmp, base, n);
			tmp[n] = '/';
			strcpy(tmp + n + 1, path);
		}
		of_put(of);
		if (!fits)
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

/* A VFS request about one path (with words w0-w2), with what it answers in m. */
static long vfs_call(uint32_t label, int dirfd, const char *path, uint64_t w0, uint64_t w1,
		     void *rbuf, size_t rmax, struct ipc_msg *m, uint64_t w2)
{
	char abs[PATH_MAX];
	int vfs = vfs_handle();
	long r;

	if (vfs < 0)
		return vfs;
	if ((r = abspath(dirfd, path, abs)) < 0)
		return r;
	*m = (struct ipc_msg){ .tag = label, .w = { w0, w1, w2 }, .sbuf = abs, .slen = strlen(abs),
			       .rbuf = rbuf, .rmax = rmax };
	return ipc_rpc(vfs, m);
}

/* The flags the VFS and file systems are told of. */
#define OPEN_FLAGS (O_ACCMODE | O_CREAT | O_EXCL | O_TRUNC | O_APPEND | O_DIRECTORY | O_NOFOLLOW)

long lx_openat(int dirfd, const char *path, int flags, mode_t mode)
{
	char abs[PATH_MAX];
	struct ipc_msg m;
	long r;

	if ((r = abspath(dirfd, path, abs)) < 0)
		return r;
	if (flags & O_CREAT)
		mode &= ~cmask;
	r = vfs_call(VFS_OPEN, AT_FDCWD, abs, flags & OPEN_FLAGS, mode, NULL, 0, &m, 0);
	if (r < 0)
		return r;
	struct ofile *of = of_new(OF_FILE, m.w[3], flags & (O_ACCMODE | O_APPEND | O_NONBLOCK));
	if (!of || !(of->path = strdup(abs))) {
		file_close(m.w[3]);
		free(of);
		return -ENOMEM;
	}
	return fd_install(of, 0, flags & O_CLOEXEC);
}

/* A handle to the file at path (flags: O_RDONLY, O_DIRECTORY, O_NOFOLLOW), for libc's own use. */
int path_open_handle(const char *path, int flags)
{
	struct ipc_msg m;
	long r = vfs_call(VFS_OPEN, AT_FDCWD, path, flags & OPEN_FLAGS, 0, NULL, 0, &m, 0);
	return r < 0 ? r : (int)m.w[3];
}

long lx_open(const char *path, int flags, mode_t mode)
{
	return lx_openat(AT_FDCWD, path, flags, mode);
}

/* Asked of the VFS by path, so no permission to read the file is needed. */
long lx_newfstatat(int dirfd, const char *path, struct stat *st, int flags)
{
	struct io_stat io;
	struct ipc_msg m;

	if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH | AT_NO_AUTOMOUNT))
		return -EINVAL;
	if ((flags & AT_EMPTY_PATH) && !*path)
		return lx_fstat(dirfd, st);
	long r = vfs_call(flags & AT_SYMLINK_NOFOLLOW ? VFS_LSTAT : VFS_STAT, dirfd, path, 0, 0,
			  &io, sizeof(io), &m, 0);
	if (r == 0 && m.rlen != sizeof(io))
		r = -EIO;
	if (r == 0)
		stat_from_io(st, &io);
	return r;
}

long lx_stat(const char *path, struct stat *st)
{
	return lx_newfstatat(AT_FDCWD, path, st, 0);
}

long lx_lstat(const char *path, struct stat *st)
{
	return lx_newfstatat(AT_FDCWD, path, st, AT_SYMLINK_NOFOLLOW);
}

/* A link's target, not terminated; its length (at most n). */
long lx_readlinkat(int dirfd, const char *path, char *buf, size_t n)
{
	struct ipc_msg m;
	if ((long)n <= 0)
		return -EINVAL;
	long r = vfs_call(VFS_READLINK, dirfd, path, 0, 0, buf, n, &m, 0);
	return r < 0 ? r : (long)m.rlen;
}

long lx_readlink(const char *path, char *buf, size_t n)
{
	return lx_readlinkat(AT_FDCWD, path, buf, n);
}

long lx_fchmodat(int dirfd, const char *path, mode_t mode)
{
	struct ipc_msg m;
	return vfs_call(VFS_CHMOD, dirfd, path, 0, mode & 07777, NULL, 0, &m, 0);
}

long lx_fchownat(int dirfd, const char *path, uid_t uid, gid_t gid, int flags)
{
	struct ipc_msg m;
	if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH))
		return -EINVAL;
	if ((flags & AT_EMPTY_PATH) && !*path)
		return lx_fchown(dirfd, uid, gid);
	return vfs_call(VFS_CHOWN, dirfd, path, uid, gid, NULL, 0, &m,
			flags & AT_SYMLINK_NOFOLLOW ? IO_NOFOLLOW : 0);
}

/* By the path the descriptor was opened as. */
static long by_path(int fd, long (*fn)(int, const char *, uint64_t, uint64_t),
		    uint64_t a, uint64_t b)
{
	struct ofile *of = fd_get(fd);
	if (!of)
		return -EBADF;
	long r = of->path ? fn(AT_FDCWD, of->path, a, b) : -EINVAL;
	of_put(of);
	return r;
}

static long chmod_fn(int dirfd, const char *path, uint64_t mode, uint64_t unused)
{
	return lx_fchmodat(dirfd, path, mode);
}

static long chown_fn(int dirfd, const char *path, uint64_t uid, uint64_t gid)
{
	return lx_fchownat(dirfd, path, uid, gid, 0);
}

long lx_fchmod(int fd, mode_t mode)
{
	return by_path(fd, chmod_fn, mode, 0);
}

long lx_fchown(int fd, uid_t uid, gid_t gid)
{
	return by_path(fd, chown_fn, uid, gid);
}

/*
 * Permissions from the file's mode and our credentials (there is no
 * set-user-id, so real and effective are the same).  Root may do
 * anything but execute a file without any execute bit.
 */
long lx_faccessat(int dirfd, const char *path, int mode, int flags)
{
	struct stat st;
	struct cred cr;
	unsigned bits;

	if (mode & ~7)
		return -EINVAL;
	long r = lx_newfstatat(dirfd, path, &st, flags & AT_SYMLINK_NOFOLLOW);
	if (r < 0)
		return r;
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
	return (bits & mode & 7) == (unsigned)mode ? 0 : -EACCES;
}

/* A time for VFS_UTIMES (seconds: the file systems keep no finer times). */
static int64_t io_time(const struct timespec *ts)
{
	return !ts || ts->tv_nsec == UTIME_NOW ? IO_TIME_NOW :
	       ts->tv_nsec == UTIME_OMIT ? IO_TIME_OMIT : ts->tv_sec;
}

/* With no path, of the file dirfd is (futimens). */
long lx_utimensat(int dirfd, const char *path, const struct timespec times[2], int flags)
{
	struct ipc_msg m;
	long r;

	if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH))
		return -EINVAL;
	for (int i = 0; times && i < 2; i++)
		if (times[i].tv_nsec != UTIME_NOW && times[i].tv_nsec != UTIME_OMIT &&
		    (times[i].tv_nsec < 0 || times[i].tv_nsec >= 1000000000))
			return -EINVAL;
	int64_t at = io_time(times ? &times[0] : NULL), mt = io_time(times ? &times[1] : NULL);
	uint64_t nofollow = flags & AT_SYMLINK_NOFOLLOW ? IO_NOFOLLOW : 0;
	if (!path || (!*path && (flags & AT_EMPTY_PATH))) {
		struct ofile *of = fd_get(dirfd);
		if (!of)
			return -EBADF;
		r = of->path ? vfs_call(VFS_UTIMES, AT_FDCWD, of->path, at, mt, NULL, 0, &m, 0) :
		    -ENOSYS;
		of_put(of);
		return r;
	}
	return vfs_call(VFS_UTIMES, dirfd, path, at, mt, NULL, 0, &m, nofollow);
}

long lx_mkdirat(int dirfd, const char *path, mode_t mode)
{
	struct ipc_msg m;
	return vfs_call(VFS_MKDIR, dirfd, path, 0, mode & ~cmask & 07777, NULL, 0, &m, 0);
}

long lx_unlinkat(int dirfd, const char *path, int flags)
{
	struct ipc_msg m;
	if (flags & ~AT_REMOVEDIR)
		return -EINVAL;
	return vfs_call(flags & AT_REMOVEDIR ? VFS_RMDIR : VFS_UNLINK, dirfd, path, 0, 0,
			NULL, 0, &m, 0);
}

/* A request with two strings: a path and b (a path too, unless a symlink's target). */
static long two_strings(uint32_t label, int adir, const char *a, int bdir, const char *b,
			bool b_is_path, uint64_t w0)
{
	char buf[2 * PATH_MAX];
	int vfs = vfs_handle();
	long r;

	if (vfs < 0)
		return vfs;
	if ((r = abspath(adir, a, buf)) < 0)
		return r;
	size_t len = strlen(buf) + 1;
	if (b_is_path)
		r = abspath(bdir, b, buf + len);
	else if (strlen(b) >= PATH_MAX)
		r = -ENAMETOOLONG;
	else
		strcpy(buf + len, b);
	if (r < 0)
		return r;
	len += strlen(buf + len);
	struct ipc_msg m = { .tag = label, .w = { w0 }, .sbuf = buf, .slen = len };
	return ipc_rpc(vfs, &m);
}

long lx_renameat2(int olddir, const char *old, int newdir, const char *new, unsigned flags)
{
	return flags ? -EINVAL : two_strings(VFS_RENAME, olddir, old, newdir, new, true, 0);
}

long lx_linkat(int olddir, const char *old, int newdir, const char *new, int flags)
{
	if (flags & ~AT_SYMLINK_FOLLOW)
		return -EINVAL;
	return two_strings(VFS_LINK, olddir, old, newdir, new, true, 0);
}

/* The target is kept as it is given: a relative one is from the link's directory. */
long lx_symlinkat(const char *target, int dirfd, const char *path)
{
	return two_strings(VFS_SYMLINK, dirfd, path, AT_FDCWD, target, false, 0);
}

long lx_umask(mode_t mask)
{
	mode_t old = cmask;
	cmask = mask & 0777;
	return old;
}

long lx_chdir(const char *path)
{
	char abs[PATH_MAX];
	struct stat st;
	long r;

	if ((r = abspath(AT_FDCWD, path, abs)) < 0 || (r = lx_stat(abs, &st)) < 0)
		return r;
	if (!S_ISDIR(st.st_mode))
		return -ENOTDIR;
	strcpy(__cwd, abs);
	return 0;
}

long lx_fchdir(int fd)
{
	struct ofile *of = fd_get(fd);
	if (!of)
		return -EBADF;
	long r = of->path ? lx_chdir(of->path) : -ENOTDIR;
	of_put(of);
	return r;
}

/* Linux's getcwd returns the length, with the terminating NUL. */
long lx_getcwd(char *buf, size_t size)
{
	size_t n = strlen(__cwd) + 1;
	if (n > size)
		return -ERANGE;
	memcpy(buf, __cwd, n);
	return n;
}

/* Linux's struct statfs, from the server's struct io_statvfs. */
static long statfs_path(const char *path, struct statfs *sf)
{
	struct io_statvfs io;
	struct ipc_msg m;
	long r = vfs_call(VFS_STATFS, AT_FDCWD, path, 0, 0, &io, sizeof(io), &m, 0);

	if (r == 0 && m.rlen != sizeof(io))
		r = -EIO;
	if (r == 0)
		*sf = (struct statfs){
			.f_bsize = io.bsize, .f_frsize = io.frsize, .f_blocks = io.blocks,
			.f_bfree = io.bfree, .f_bavail = io.bavail, .f_files = io.files,
			.f_ffree = io.ffree, .f_fsid = { { io.fsid, io.fsid >> 32 } },
			.f_flags = io.flag, .f_namelen = io.namemax,
		};
	return r;
}

long lx_statfs(const char *path, struct statfs *sf)
{
	return statfs_path(path, sf);
}

long lx_fstatfs(int fd, struct statfs *sf)
{
	struct ofile *of = fd_get(fd);
	if (!of)
		return -EBADF;
	long r = of->path ? statfs_path(of->path, sf) : -ENOSYS;
	of_put(of);
	return r;
}

long lx_truncate(const char *path, off_t len)
{
	long fd = lx_open(path, O_WRONLY, 0);
	if (fd < 0)
		return fd;
	long r = lx_ftruncate(fd, len);
	lx_close(fd);
	return r;
}

/* --------------------------------------- mounts (Inix's, <inix/server.h>) */

int vfs_bind(const char *path, const char *dir)
{
	return __seterr(two_strings(VFS_BIND, AT_FDCWD, path, AT_FDCWD, dir, true, 0));
}

int vfs_union(const char *path, const char *dir, unsigned where)
{
	return __seterr(two_strings(VFS_BIND, AT_FDCWD, path, AT_FDCWD, dir, true, where));
}

/* VFS_MOUNT of a file system's handle, or (flags VFS_MOUNT_FILE) a file's. */
static int mount_handle(const char *path, int h, unsigned flags, const char *what)
{
	char buf[2 * PATH_MAX];
	int vfs = vfs_handle();
	long r;

	if (vfs < 0)
		return __seterr(vfs);
	if ((r = abspath(AT_FDCWD, path, buf)) < 0)
		return __seterr(r);
	size_t len = strlen(buf) + 1, wlen = what ? strlen(what) : 0;
	if (len + wlen > sizeof(buf))
		return __seterr(-ENAMETOOLONG);
	memcpy(buf + len, what, wlen);
	struct ipc_msg m = { .tag = VFS_MOUNT | IPC_TAG_HANDLE, .w = { flags, 0, 0, h },
			     .sbuf = buf, .slen = len + wlen };
	return __seterr(ipc_rpc(vfs, &m));
}

int vfs_mount(const char *path, int fs, const char *what)
{
	return mount_handle(path, fs, 0, what);
}

int vfs_mount_file(const char *path, int fd, const char *what)
{
	struct ofile *of = fd_get(fd);
	int r = !of ? __seterr(-EBADF)
	      : of->type != OF_FILE || !of->handle ? __seterr(-EINVAL)
	      : mount_handle(path, of->handle, VFS_MOUNT_FILE, what);
	if (of)
		of_put(of);
	return r;
}

int vfs_getmount(int i, char *path, size_t pathlen, char *what, size_t whatlen)
{
	return vfs_getmount_of(0, i, path, pathlen, what, whatlen);
}

int vfs_getmount_of(int pid, int i, char *path, size_t pathlen, char *what, size_t whatlen)
{
	char buf[2 * PATH_MAX];
	int vfs = vfs_handle();

	if (vfs < 0)
		return __seterr(vfs);
	struct ipc_msg m = { .tag = VFS_MOUNTS, .w = { i, pid } };
	long r = ipc_rpc_str(vfs, &m, buf, sizeof(buf));
	if (r < 0)
		return __seterr(r);
	size_t plen = strlen(buf);
	snprintf(path, pathlen, "%s", buf);
	snprintf(what, whatlen, "%s", plen < m.rlen ? buf + plen + 1 : "");
	return 0;
}

/* sync(2): every file system the namespace sees writes everything back. */
long lx_sync(void)
{
	int vfs = vfs_handle();
	if (vfs >= 0)
		ipc_call(vfs, &(struct ipc_msg){ .tag = VFS_SYNC });
	return 0;
}

int vfs_unmount(const char *path)
{
	struct ipc_msg m;
	return __seterr(vfs_call(VFS_UNMOUNT, AT_FDCWD, path, 0, 0, NULL, 0, &m, 0));
}

int vfs_remount(const char *path)
{
	struct ipc_msg m;
	return __seterr(vfs_call(VFS_REMOUNT, AT_FDCWD, path, 0, 0, NULL, 0, &m, 0));
}
