/*
 * File descriptors and the POSIX I/O calls on them (see gen/fd.h).
 * Reads and writes on served files are IPC calls with the data as bulk;
 * the offset lives here, in the open file object.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include <inix/tty.h>
#include "../gen/fd.h"

struct ofile *__fd_table[FD_MAX];

long __seterr(long r)
{
	if (r < 0) {
		errno = -r;
		return -1;
	}
	return r;
}

struct ofile *__fd_get(int fd)
{
	if (fd < 0 || fd >= FD_MAX)
		return NULL;
	return __fd_table[fd];
}

struct ofile *__ofile_new(enum ofile_type type, int handle, unsigned flags)
{
	struct ofile *of = calloc(1, sizeof(*of));
	if (of) {
		of->type = type;
		of->handle = handle;
		of->flags = flags;
	}
	return of;
}

/* Install of at the lowest free descriptor >= min (exactly min if free). */
int __fd_install(struct ofile *of, int min)
{
	if (!of)
		return -ENOMEM;
	for (int fd = min; fd >= 0 && fd < FD_MAX; fd++) {
		if (!__fd_table[fd]) {
			__fd_table[fd] = of;
			of->refs++;
			return fd;
		}
	}
	return -EMFILE;
}

/* Send a request about an open file; returns the server's w[0] result. */
static long file_call(struct ofile *of, struct ipc_msg *m)
{
	return ipc_rpc(of->handle, m);
}

static void ofile_release(struct ofile *of)
{
	if (--of->refs > 0)
		return;
	if (of->type == OF_FILE) {
		struct ipc_msg m = { .tag = FILE_CLOSE };
		ipc_call(of->handle, &m);
		sys_handle_close(of->handle);
	} else if (of->type == OF_EPOLL) {
		__epoll_free(of->epoll);
	} else if (of->type == OF_MEMOBJ && of->handle) {
		sys_handle_close(of->handle);   /* (mappings keep the pages) */
	} else if (of->type == OF_PROC) {
		sys_handle_close(of->handle);
	}
	free(of);
}

int close(int fd)
{
	struct ofile *of = __fd_get(fd);
	if (!of)
		return __seterr(-EBADF);
	__fd_table[fd] = NULL;
	ofile_release(of);
	return 0;
}

void __fd_close_all(void)
{
	for (int fd = 0; fd < FD_MAX; fd++)
		if (__fd_table[fd])
			close(fd);
}

ssize_t pread(int fd, void *buf, size_t n, off_t off)
{
	struct ofile *of = __fd_get(fd);
	if (!of)
		return __seterr(-EBADF);
	if (of->type == OF_KLOG)
		return 0;       /* the kernel log has no input */
	if (of->type == OF_PROC) {
		if (n < sizeof(int))
			return __seterr(-EINVAL);
		long st = sys_wait(of->handle, 0);      /* (a signal: EINTR) */
		if (st < 0)
			return __seterr(st);
		*(int *)buf = st;
		return sizeof(int);
	}
	if (of->type != OF_FILE)
		return __seterr(-EINVAL);
	if ((of->flags & O_ACCMODE) == O_WRONLY)
		return __seterr(-EBADF);
	if (n > IPC_MAX_BULK)
		n = IPC_MAX_BULK;   /* short reads are allowed */
	struct ipc_msg m = { .tag = FILE_READ, .w = { off, n }, .rbuf = buf, .rmax = n };
	long r = file_call(of, &m);
	return __seterr(r < 0 ? r : (long)m.rlen);
}

ssize_t read(int fd, void *buf, size_t n)
{
	struct ofile *of = __fd_get(fd);
	ssize_t r = pread(fd, buf, n, of ? of->offset : 0);
	if (r > 0)
		of->offset += r;
	return r;
}

ssize_t pwrite(int fd, const void *buf, size_t n, off_t off)
{
	struct ofile *of = __fd_get(fd);
	size_t done = 0;

	if (!of)
		return __seterr(-EBADF);
	if (of->type == OF_EPOLL || of->type == OF_MEMOBJ || of->type == OF_PROC)
		return __seterr(-EINVAL);
	if (of->type == OF_KLOG) {
		while (done < n) {
			long r = sys_debug_write((const char *)buf + done, n - done);
			if (r <= 0)
				return done ? (ssize_t)done : __seterr(r);
			done += r;
		}
		return done;
	}
	if ((of->flags & O_ACCMODE) == O_RDONLY)
		return __seterr(-EBADF);
	while (done < n) {
		size_t chunk = n - done < IPC_MAX_BULK ? n - done : IPC_MAX_BULK;
		struct ipc_msg m = { .tag = FILE_WRITE,
				     .w = { off < 0 ? (uint64_t)-1 : (uint64_t)(off + done) },
				     .sbuf = (const char *)buf + done, .slen = chunk };
		long r = file_call(of, &m);
		if (r <= 0)
			return done ? (ssize_t)done : __seterr(r ? r : -EIO);
		done += r;
	}
	return done;
}

ssize_t write(int fd, const void *buf, size_t n)
{
	struct ofile *of = __fd_get(fd);
	if (!of)
		return __seterr(-EBADF);
	ssize_t r = pwrite(fd, buf, n, of->flags & O_APPEND ? -1 : of->offset);
	if (r > 0)
		of->offset += r;
	if (r < 0 && errno == EPIPE)
		raise(SIGPIPE);         /* as Unix does when no reader is left */
	return r;
}

int fstat(int fd, struct stat *st)
{
	struct ofile *of = __fd_get(fd);
	if (!of)
		return __seterr(-EBADF);
	if (of->type == OF_KLOG) {
		memset(st, 0, sizeof(*st));
		st->st_mode = S_IFCHR | 0222;
		return 0;
	}
	if (of->type == OF_MEMOBJ) {
		memset(st, 0, sizeof(*st));
		st->st_mode = S_IFREG | 0600;
		st->st_size = of->handle ? sys_memobj_size(of->handle) : 0;
		st->st_blksize = 4096;
		return 0;
	}
	if (of->type != OF_FILE)
		return __seterr(-EINVAL);
	struct ipc_msg m = { .tag = FILE_STAT, .rbuf = st, .rmax = sizeof(*st) };
	return __seterr(file_call(of, &m));
}

off_t lseek(int fd, off_t off, int whence)
{
	struct ofile *of = __fd_get(fd);
	struct stat st;

	if (!of)
		return __seterr(-EBADF);
	switch (whence) {
	case SEEK_SET:
		break;
	case SEEK_CUR:
		off += of->offset;
		break;
	case SEEK_END:
		if (fstat(fd, &st) < 0)
			return -1;
		off += st.st_size;
		break;
	default:
		return __seterr(-EINVAL);
	}
	if (off < 0)
		return __seterr(-EINVAL);
	of->offset = off;
	return off;
}

int ftruncate(int fd, off_t len)
{
	struct ofile *of = __fd_get(fd);
	if (of && of->type == OF_MEMOBJ)
		return __seterr(__memfd_truncate(of, len));
	if (!of || of->type != OF_FILE)
		return __seterr(-EBADF);
	struct ipc_msg m = { .tag = FILE_TRUNCATE, .w = { len } };
	return __seterr(file_call(of, &m));
}

int fsync(int fd)
{
	struct ofile *of = __fd_get(fd);
	if (!of)
		return __seterr(-EBADF);
	if (of->type != OF_FILE)
		return 0;
	struct ipc_msg m = { .tag = FILE_SYNC };
	return __seterr(file_call(of, &m));
}

int isatty(int fd)
{
	struct stat st;
	return fstat(fd, &st) == 0 && S_ISCHR(st.st_mode);
}

static long tty_ioctl(int fd, uint64_t req, uint64_t arg, struct ipc_msg *m)
{
	struct ofile *of = __fd_get(fd);
	if (!of || of->type != OF_FILE)
		return -ENOTTY;
	*m = (struct ipc_msg){ .tag = FILE_IOCTL, .w = { req, arg } };
	return file_call(of, m);
}

int tty_getsize(int fd, int *cols, int *rows)
{
	struct ipc_msg m;
	long r = tty_ioctl(fd, IOCTL_TTY_SIZE, 0, &m);
	if (r < 0)
		return __seterr(r);
	*cols = m.w[1];
	*rows = m.w[2];
	return 0;
}

int tty_setraw(int fd, int raw)
{
	struct ipc_msg m;
	return __seterr(tty_ioctl(fd, IOCTL_TTY_RAW, raw, &m));
}

int tcsetpgrp(int fd, pid_t pgid)
{
	struct ipc_msg m;
	return __seterr(tty_ioctl(fd, IOCTL_TTY_SETPGRP, pgid, &m));
}

pid_t tcgetpgrp(int fd)
{
	struct ipc_msg m;
	long r = tty_ioctl(fd, IOCTL_TTY_GETPGRP, 0, &m);
	return r < 0 ? __seterr(r) : (pid_t)m.w[1];
}

int tty_setsize(int fd, int cols, int rows)
{
	struct ofile *of = __fd_get(fd);
	if (!of || of->type != OF_FILE)
		return __seterr(-ENOTTY);
	struct ipc_msg m = { .tag = FILE_IOCTL, .w = { IOCTL_TTY_SETSIZE, cols, rows } };
	return __seterr(file_call(of, &m));
}

/* A pty: its master and its slave, open files of the pty server. */
int pty_open(int *master, int *slave)
{
	static int server;
	struct ipc_msg m = { .tag = PTY_OPEN };
	long r;

	if (!server && (server = ns_lookup("pty", false)) < 0) {
		r = server;
		server = 0;
		return __seterr(r);
	}
	if ((r = ipc_rpc(server, &m)) < 0)
		return __seterr(r);
	int mh = m.w[3];
	m = (struct ipc_msg){ .tag = PTY_SLAVE };
	if ((r = ipc_rpc(mh, &m)) < 0) {
		m = (struct ipc_msg){ .tag = FILE_CLOSE };
		ipc_call(mh, &m);
		sys_handle_close(mh);
		return __seterr(r);
	}
	int sh = m.w[3];
	*master = __fd_install(__ofile_new(OF_FILE, mh, O_RDWR), 0);
	*slave = __fd_install(__ofile_new(OF_FILE, sh, O_RDWR), 0);
	if (*master < 0 || *slave < 0)
		return __seterr(-EMFILE);   /* (leaks the ends; out of descriptors anyway) */
	return 0;
}

/* A pipe: two open files of the pipe server, found through the name service. */
int pipe(int fds[2])
{
	static int server;
	struct ipc_msg m = { .tag = PIPE_CREATE };
	long r;

	if (!server && (server = ns_lookup("pipe", true)) < 0) {
		r = server;
		server = 0;
		return __seterr(r);
	}
	if ((r = ipc_rpc(server, &m)) < 0)
		return __seterr(r);
	int rh = m.w[3];
	m = (struct ipc_msg){ .tag = PIPE_WRITER };
	if ((r = ipc_rpc(rh, &m)) < 0) {
		m = (struct ipc_msg){ .tag = FILE_CLOSE };
		ipc_call(rh, &m);
		sys_handle_close(rh);
		return __seterr(r);
	}
	int wh = m.w[3];
	fds[0] = __fd_install(__ofile_new(OF_FILE, rh, O_RDONLY), 0);
	fds[1] = __fd_install(__ofile_new(OF_FILE, wh, O_WRONLY), 0);
	if (fds[0] < 0 || fds[1] < 0)
		return __seterr(-EMFILE);   /* (leaks the ends; out of descriptors anyway) */
	return 0;
}

int dup2(int fd, int newfd)
{
	struct ofile *of = __fd_get(fd);
	if (!of || newfd < 0 || newfd >= FD_MAX)
		return __seterr(-EBADF);
	if (fd == newfd)
		return newfd;
	if (__fd_table[newfd])
		close(newfd);
	__fd_table[newfd] = of;
	of->refs++;
	return newfd;
}

int dup(int fd)
{
	struct ofile *of = __fd_get(fd);
	if (!of)
		return __seterr(-EBADF);
	return __seterr(__fd_install(of, 0));
}

pid_t getpid(void)
{
	return sys_getpid();
}

unsigned sleep(unsigned seconds)
{
	sys_sleep(seconds * 1000000000ull);
	return 0;
}

int usleep(useconds_t usec)
{
	sys_sleep(usec * 1000ull);
	return 0;
}
