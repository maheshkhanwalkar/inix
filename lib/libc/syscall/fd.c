/*
 * The descriptor table (see fd.h), and the calls that only change it:
 * close, dup, dup2, dup3, fcntl.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <syslog.h>
#include <inix/sys.h>
#include "atomic.h"
#include "fd.h"
#include "lx.h"
#include "lock.h"

static struct ofile *table[FD_MAX];
static bool cloexec[FD_MAX];
static volatile int table_lock[1];

struct ofile *of_new(enum of_type type, int handle, unsigned flags)
{
	struct ofile *of = calloc(1, sizeof(*of));
	if (of) {
		of->type = type;
		of->handle = handle;
		of->flags = flags;
		of->refs = 1;
	}
	return of;
}

/*
 * A kernel log file on log handle log (ours now), for descriptor fd:
 * its lines are the daemon facility's, at err from standard error.
 */
struct ofile *of_new_klog(int log, int fd)
{
	struct ofile *of = of_new(OF_KLOG, log, O_WRONLY);
	if (of)
		of->pri = LOG_DAEMON | (fd == 2 ? LOG_ERR : LOG_INFO);
	return of;
}

static void of_release(struct ofile *of)
{
	switch (of->type) {
	case OF_FILE:
		file_close(of->handle);
		break;
	case OF_EPOLL:
		epoll_free(of->epoll);
		break;
	case OF_MEMOBJ:
	case OF_PROC:
		if (of->handle)
			sys_handle_close(of->handle);
		break;
	case OF_KLOG:
		klog_flush(of);         /* (a last line without its newline) */
		free(of->line);
		if (of->handle)
			sys_handle_close(of->handle);
		break;
	}
	free(of->path);
	free(of);
}

/*
 * fork (fork.c): the table is not changed under it (-1), and is ours
 * again after (0, in the parent); in the child (1), which has only the
 * forking thread, no other thread holds a lock of it, or of an open file.
 */
void fd_atfork(int who)
{
	if (who < 0) {
		LOCK(table_lock);
	} else if (who == 0) {
		UNLOCK(table_lock);
	} else {
		table_lock[0] = 0;
		for (int fd = 0; fd < FD_MAX; fd++)
			if (table[fd])
				table[fd]->lock[0] = 0;
	}
}

void of_put(struct ofile *of)
{
	if (of && a_fetch_add(&of->refs, -1) == 1)
		of_release(of);
}

struct ofile *fd_get(int fd)
{
	struct ofile *of = NULL;

	if (fd < 0 || fd >= FD_MAX)
		return NULL;
	LOCK(table_lock);
	if ((of = table[fd]))
		a_inc(&of->refs);
	UNLOCK(table_lock);
	return of;
}

/* Put of at fd (the table locked), closing what was there. */
static struct ofile *place(struct ofile *of, int fd, bool exec)
{
	struct ofile *old = table[fd];
	table[fd] = of;
	cloexec[fd] = exec;
	return old;
}

/*
 * New descriptors are below RLIMIT_NOFILE's soft limit (the kernel
 * keeps it; we ask once) and FD_MAX.  (dup2 may place one above it, as
 * may our parent: those are as good as any.)
 */
static int limit = -1;

static int fd_limit(void)
{
	struct krlimit l;
	if (limit < 0)
		limit = sys_rlimit(RLIMIT_NOFILE, NULL, &l) == 0 && l.cur < FD_MAX ? (int)l.cur
										  : FD_MAX;
	return limit;
}

void fd_set_limit(uint64_t cur)
{
	limit = cur < FD_MAX ? (int)cur : FD_MAX;
}

int fd_install(struct ofile *of, int min, bool exec)
{
	if (!of)
		return -ENOMEM;
	int max = fd_limit();
	LOCK(table_lock);
	for (int fd = min < 0 ? 0 : min; fd < max; fd++) {
		if (!table[fd]) {
			place(of, fd, exec);
			UNLOCK(table_lock);
			return fd;
		}
	}
	UNLOCK(table_lock);
	of_put(of);
	return -EMFILE;
}

int fd_install_at(struct ofile *of, int fd, bool exec)
{
	if (fd < 0 || fd >= FD_MAX) {
		of_put(of);
		return -EBADF;
	}
	LOCK(table_lock);
	struct ofile *old = place(of, fd, exec);
	UNLOCK(table_lock);
	of_put(old);
	return fd;
}

/* vfork's (vfork.c): the whole table kept, with references, and put back. */
void fd_table_save(struct ofile **of, bool *exec)
{
	LOCK(table_lock);
	for (int fd = 0; fd < FD_MAX; fd++) {
		if ((of[fd] = table[fd]))
			a_inc(&of[fd]->refs);
		exec[fd] = cloexec[fd];
	}
	UNLOCK(table_lock);
}

/* (The table's files take the place of the kept ones in of[], and go.) */
void fd_table_restore(struct ofile **of, const bool *exec)
{
	LOCK(table_lock);
	for (int fd = 0; fd < FD_MAX; fd++)
		of[fd] = place(of[fd], fd, exec[fd]);
	UNLOCK(table_lock);
	for (int fd = 0; fd < FD_MAX; fd++)
		of_put(of[fd]);
}

bool fd_cloexec(int fd)
{
	return fd >= 0 && fd < FD_MAX && cloexec[fd];
}

/* Close those marked close-on-exec, or all. */
static void close_many(bool all)
{
	for (int fd = 0; fd < FD_MAX; fd++) {
		struct ofile *of = NULL;
		LOCK(table_lock);
		if (all || cloexec[fd])
			of = place(NULL, fd, false);
		UNLOCK(table_lock);
		of_put(of);
	}
}

void fd_close_exec(void)
{
	close_many(false);
}

void fd_close_all(void)
{
	close_many(true);
}

long lx_close(int fd)
{
	if (fd < 0 || fd >= FD_MAX)
		return -EBADF;
	LOCK(table_lock);
	struct ofile *of = place(NULL, fd, false);
	UNLOCK(table_lock);
	if (!of)
		return -EBADF;
	of_put(of);
	return 0;
}

long lx_dup(int fd)
{
	struct ofile *of = fd_get(fd);
	return of ? fd_install(of, 0, false) : -EBADF;
}

long lx_dup3(int fd, int newfd, int flags)
{
	if (flags & ~O_CLOEXEC)
		return -EINVAL;
	if (fd == newfd)
		return -EINVAL;
	struct ofile *of = fd_get(fd);
	if (!of)
		return -EBADF;
	return fd_install_at(of, newfd, flags & O_CLOEXEC);
}

long lx_dup2(int fd, int newfd)
{
	if (fd == newfd) {
		struct ofile *of = fd_get(fd);
		of_put(of);
		return of ? newfd : -EBADF;
	}
	return lx_dup3(fd, newfd, 0);
}

/* The status flags fcntl may change. */
#define SETFL_MASK (O_APPEND | O_NONBLOCK)

long lx_fcntl(int fd, int cmd, long arg)
{
	struct ofile *of = fd_get(fd);
	long r = 0;

	if (!of)
		return -EBADF;
	switch (cmd) {
	case F_DUPFD:
	case F_DUPFD_CLOEXEC:
		return fd_install(of, arg, cmd == F_DUPFD_CLOEXEC);
	case F_GETFD:
		r = fd_cloexec(fd) ? FD_CLOEXEC : 0;
		break;
	case F_SETFD:
		LOCK(table_lock);
		if (table[fd] == of)
			cloexec[fd] = arg & FD_CLOEXEC;
		UNLOCK(table_lock);
		break;
	case F_GETFL:
		r = of_flags(of) & ~O_TTY_RAW;
		break;
	case F_SETFL:
		of_change_flags(of, SETFL_MASK, arg & SETFL_MASK);
		break;
	case F_GETLK:
	case F_SETLK:
	case F_SETLKW:
	case F_OFD_GETLK:
	case F_OFD_SETLK:
	case F_OFD_SETLKW:
		r = lx_fcntl_lock(fd, cmd, (struct flock *)arg);   /* (io.c) */
		break;
	default:
		r = -EINVAL;
	}
	of_put(of);
	return r;
}
