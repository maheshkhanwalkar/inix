/*
 * File descriptors and the POSIX I/O calls built on them.  For now only
 * kernel log descriptors exist; IPC-backed files come with the servers.
 */
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <inix/sys.h>
#include "../gen/fd.h"

struct fd __fds[FD_MAX];

struct fd *__fd_get(int fd)
{
	if (fd < 0 || fd >= FD_MAX || __fds[fd].type == FD_FREE)
		return NULL;
	return &__fds[fd];
}

int __fd_alloc(int min)
{
	for (int fd = min; fd < FD_MAX; fd++)
		if (__fds[fd].type == FD_FREE)
			return fd;
	return -EMFILE;
}

/* Turn a kernel/server result into the POSIX convention. */
static long ret(long r)
{
	if (r < 0) {
		errno = -r;
		return -1;
	}
	return r;
}

ssize_t write(int fd, const void *buf, size_t n)
{
	struct fd *f = __fd_get(fd);
	if (!f)
		return ret(-EBADF);
	switch (f->type) {
	case FD_KLOG: {
		size_t done = 0;
		while (done < n) {
			long r = sys_debug_write((const char *)buf + done, n - done);
			if (r <= 0)
				return done ? (ssize_t)done : ret(r);
			done += r;
		}
		return done;
	}
	default:
		return ret(-ENOSYS);
	}
}

ssize_t read(int fd, void *buf, size_t n)
{
	struct fd *f = __fd_get(fd);
	if (!f)
		return ret(-EBADF);
	if (f->type == FD_KLOG)
		return 0;       /* the kernel log has no input */
	return ret(-ENOSYS);
}

int close(int fd)
{
	struct fd *f = __fd_get(fd);
	if (!f)
		return ret(-EBADF);
	f->type = FD_FREE;
	return 0;
}

off_t lseek(int fd, off_t off, int whence)
{
	return ret(__fd_get(fd) ? -ESPIPE : -EBADF);
}

int isatty(int fd)
{
	struct fd *f = __fd_get(fd);
	return f && f->type == FD_KLOG;
}

int dup2(int fd, int newfd)
{
	struct fd *f = __fd_get(fd);
	if (!f || newfd < 0 || newfd >= FD_MAX)
		return ret(-EBADF);
	if (fd != newfd)
		__fds[newfd] = *f;
	return newfd;
}

int dup(int fd)
{
	int nfd = __fd_alloc(0);
	return nfd < 0 ? ret(nfd) : dup2(fd, nfd);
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

int open(const char *path, int flags, ...)
{
	return ret(-ENOENT);    /* no file servers yet */
}
