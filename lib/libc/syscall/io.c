/*
 * I/O on descriptors: read, write and their variants, lseek, fstat,
 * ftruncate, fsync, getdents64, ioctl (terminals; devices' in
 * ioctl.c), pipe2 and eventfd.  Reads and
 * writes on served files are IPC calls with the data as bulk; the
 * offset lives here, in the open file object.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <asm/ioctl.h>
#include <drm/drm.h>
#include <linux/dma-buf.h>
#include <linux/input.h>
#include <sound/asound.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include "fd.h"
#include "lx.h"
#include "lock.h"

/*
 * Have we set a POSIX record lock (fcntl's F_SETLK, F_SETLKW; lockf)?
 * Those are the process's: closing any descriptor of the file lets go of
 * them, which FILE_CLOSE tells its server (a round trip).  A process that
 * has set none (nearly every one) closes the handle alone: the server
 * hears from the kernel when the last handle of a file goes, which lets
 * go of flock's and the F_OFD_ locks, the open file's.  (Not kept across
 * exec: a lock set before it is let go at exit, or by unlocking it.)
 */
static bool posix_locks;

long file_close(int handle)
{
	if (__atomic_load_n(&posix_locks, __ATOMIC_RELAXED)) {
		struct ipc_msg m = { .tag = FILE_CLOSE };
		ipc_call(handle, &m);
	}
	return sys_handle_close(handle);
}

/* A file's status as Linux gives it, from a server's struct io_stat. */
void stat_from_io(struct stat *st, const struct io_stat *io)
{
	*st = (struct stat){
		.st_dev = io->dev, .st_ino = io->ino, .st_mode = io->mode,
		.st_nlink = io->nlink, .st_uid = io->uid, .st_gid = io->gid,
		.st_rdev = io->rdev, .st_size = io->size, .st_blksize = io->blksize,
		.st_blocks = io->blocks,
		.st_atim = { io->atime, 0 }, .st_mtim = { io->mtime, 0 },
		.st_ctim = { io->ctime, 0 },
	};
}

long of_stat(struct ofile *of, struct stat *st)
{
	struct io_stat io;

	switch (of->type) {
	case OF_KLOG:
		*st = (struct stat){ .st_mode = S_IFCHR | 0222, .st_blksize = 4096 };
		return 0;
	case OF_MEMOBJ:
		*st = (struct stat){ .st_mode = S_IFREG | 0600, .st_blksize = 4096,
				     .st_size = of->handle ? sys_memobj_size(of->handle) : 0 };
		return 0;
	case OF_FILE: {
		struct ipc_msg m = { .tag = FILE_STAT, .rbuf = &io, .rmax = sizeof(io) };
		long r = ipc_rpc(of->handle, &m);
		if (r == 0 && m.rlen != sizeof(io))
			r = -EIO;
		if (r == 0)
			stat_from_io(st, &io);
		return r;
	}
	default:
		*st = (struct stat){ .st_mode = 0600, .st_blksize = 4096 };     /* (anonymous) */
		return 0;
	}
}

/* O_NONBLOCK, as the servers have it. */
static uint64_t nowait(const struct ofile *of)
{
	return of_flags(of) & O_NONBLOCK ? IO_NOWAIT : 0;
}

/* Whether of is a regular file, asked of its server once. */
static bool of_regular(struct ofile *of)
{
	int regular = __atomic_load_n(&of->regular, __ATOMIC_RELAXED);
	struct stat st;

	if (regular == 0) {
		regular = of_stat(of, &st) == 0 && S_ISREG(st.st_mode) ? 1 : -1;
		__atomic_store_n(&of->regular, regular, __ATOMIC_RELAXED);
	}
	return regular > 0;
}

/*
 * Read at off; or with *pos (not NULL), at the open file's position:
 * a server that keeps positions (IO_POSITION) uses its own and says
 * where it moved, which *pos gets (-1 if it keeps none, and used off).
 *
 * A request moves at most IPC_MAX_BULK.  From a regular file a longer
 * read makes as many as it needs, as POSIX has it: only the end of the
 * file makes it short (programs read a whole file in one call).  From
 * anything else it gives what one request brings: a pipe's next would
 * wait for more.
 */
static long of_read_at(struct ofile *of, void *buf, size_t n, off_t off, off_t *pos)
{
	size_t done = 0;

	switch (of->type) {
	case OF_KLOG:
		return 0;       /* the kernel log has no input */
	case OF_PROC:
		return proc_read(of, buf, n);
	case OF_TIMER:
	case OF_SIGNAL:
		return fdobj_read(of, buf, n);
	case OF_INOTIFY:
		return notify_read(of, buf, n);
	case OF_MEMOBJ:
		if (pos)
			*pos = -1;
		return memfd_rw(of, buf, n, &off, false);
	case OF_FILE:
		break;
	default:
		return -EINVAL;
	}
	if ((of_flags(of) & O_ACCMODE) == O_WRONLY)
		return -EBADF;
	if (pos)
		*pos = -1;
	for (;;) {
		size_t chunk = n - done < IPC_MAX_BULK ? n - done : IPC_MAX_BULK;
		struct ipc_msg m = { .tag = FILE_READ,
				     .w = { off + done, chunk, nowait(of) | (pos ? IO_POSITION : 0) },
				     .rbuf = (char *)buf + done, .rmax = chunk };
		long r = ipc_rpc(of->handle, &m);
		if (r < 0)
			return done ? (long)done : r;
		if (pos)
			*pos = m.w[2] & IO_POSITION ? (off_t)m.w[1] : -1;
		done += m.rlen;
		if (m.rlen < chunk || done == n || !of_regular(of))
			return done;
	}
}

static long of_pread(struct ofile *of, void *buf, size_t n, off_t off)
{
	return of_read_at(of, buf, n, off, NULL);
}

/* ---------------------------------------------------- kernel log files */

/* Write n bytes of lines to the kernel's message buffer. */
static long klog_send(const struct ofile *of, const char *p, size_t n)
{
	while (n > 0) {
		long r = sys_klog_write(of->handle, of->pri, p, n);
		if (r <= 0)
			return r ? r : -EIO;
		p += r;
		n -= r;
	}
	return 0;
}

/* (Under of->lock.) */
static long flush_line(struct ofile *of)
{
	size_t n = of->line_len;
	of->line_len = 0;
	return klog_send(of, of->line, n);
}

void klog_flush(struct ofile *of)
{
	LOCK(of->lock);
	if (of->line_len)
		flush_line(of);
	UNLOCK(of->lock);
}

/*
 * Write to a kernel log file: each line a record.  A line written in
 * parts (printf("a"), then printf("b\n")) is kept until its end comes,
 * so it is one record; whole lines go as they are.
 */
static long klog_write(struct ofile *of, const void *buf, size_t n)
{
	const char *p = buf, *end = p + n;
	long r = 0;

	LOCK(of->lock);
	if (!of->line && !(of->line = malloc(KLOG_TEXT_MAX))) {
		r = klog_send(of, p, n);        /* (no memory: as it comes) */
		p = end;
	}
	while (r == 0 && p < end) {
		const char *last = memrchr(p, '\n', end - p);
		if (!of->line_len && last) {
			r = klog_send(of, p, last + 1 - p);
			p = last + 1;
			continue;
		}
		const char *nl = memchr(p, '\n', end - p);
		size_t take = (nl ? (size_t)(nl + 1 - p) : (size_t)(end - p));
		if (take > KLOG_TEXT_MAX - of->line_len)
			take = KLOG_TEXT_MAX - of->line_len;
		memcpy(of->line + of->line_len, p, take);
		of->line_len += take;
		p += take;
		if (of->line[of->line_len - 1] == '\n' || of->line_len == KLOG_TEXT_MAX)
			r = flush_line(of);
	}
	UNLOCK(of->lock);
	return r < 0 ? r : (long)n;
}

/*
 * Write at off (-1: at the end); all of it, unless an error stops it or
 * (O_NONBLOCK) the file takes no more now.  *pos as for of_read_at.
 */
static long of_write_at(struct ofile *of, const void *buf, size_t n, off_t off, off_t *pos)
{
	size_t done = 0;

	if (of->type == OF_KLOG)
		return klog_write(of, buf, n);
	if (of->type == OF_TIMER || of->type == OF_SIGNAL)
		return fdobj_write(of, buf, n);
	if (of->type == OF_MEMOBJ) {
		long r = memfd_rw(of, (void *)buf, n, &off, true);
		if (pos)
			*pos = r >= 0 ? off + r : -1;   /* (O_APPEND's: past the end) */
		return r;
	}
	if (of->type != OF_FILE)
		return -EINVAL;
	if ((of_flags(of) & O_ACCMODE) == O_RDONLY)
		return -EBADF;
	if (pos)
		*pos = -1;
	while (done < n) {
		size_t chunk = n - done < IPC_MAX_BULK ? n - done : IPC_MAX_BULK;
		struct ipc_msg m = { .tag = FILE_WRITE,
				     .w = { off < 0 ? (uint64_t)-1 : (uint64_t)(off + done), 0,
					    nowait(of) | (pos ? IO_POSITION : 0) },
				     .sbuf = (const char *)buf + done, .slen = chunk };
		long r = ipc_rpc(of->handle, &m);
		if (pos && r >= 0)
			*pos = m.w[2] & IO_POSITION ? (off_t)m.w[1] : -1;
		if (r <= 0)
			return done ? (long)done : r ? r : -EIO;
		done += r;
		if ((size_t)r < chunk)
			break;          /* (a non-blocking pipe, say) */
	}
	return done;
}

static long of_pwrite(struct ofile *of, const void *buf, size_t n, off_t off)
{
	return of_write_at(of, buf, n, off, NULL);
}

long lx_pread64(int fd, void *buf, size_t n, off_t off)
{
	struct ofile *of = fd_get(fd);
	if (!of)
		return -EBADF;
	long r = off < 0 ? -EINVAL : of_pread(of, buf, n, off);
	of_put(of);
	return r;
}

long lx_pwrite64(int fd, const void *buf, size_t n, off_t off)
{
	struct ofile *of = fd_get(fd);
	if (!of)
		return -EBADF;
	long r = off < 0 ? -EINVAL : of_pwrite(of, buf, n, off);
	of_put(of);
	return r;
}

/*
 * At the file's offset, which moves past what was read or written.
 * A file server that keeps positions keeps the offset (IO_POSITION),
 * shared with the processes we pass the file to, as POSIX has it; ours
 * follows it.  Otherwise the offset is ours alone, and calls on one open
 * file are not made atomic with each other (a pipe's or a terminal's
 * server keeps no offset anyway).
 */
static long rw(int fd, void *buf, size_t n, bool writing)
{
	struct ofile *of = fd_get(fd);
	if (!of)
		return -EBADF;
	off_t off = of->offset, pos = -1;
	long r = writing ? of_write_at(of, buf, n, of_flags(of) & O_APPEND ? -1 : off, &pos)
			 : of_read_at(of, buf, n, off, &pos);
	if (pos >= 0 || r > 0) {
		LOCK(of->lock);
		of->offset = pos >= 0 ? pos : of->offset + r;
		UNLOCK(of->lock);
	}
	of_put(of);
	/* (Not pwrite's: Linux has none on a pipe.) */
	return writing && r == -EPIPE ? lx_epipe() : r;
}

long lx_read(int fd, void *buf, size_t n)
{
	return rw(fd, buf, n, false);
}

long lx_write(int fd, const void *buf, size_t n)
{
	return rw(fd, (void *)buf, n, true);
}

/* One buffer after another, stopping at a short transfer. */
static long rwv(int fd, const struct iovec *iov, int cnt, off_t off, bool writing)
{
	long total = 0;

	if (cnt < 0 || cnt > IOV_MAX)
		return -EINVAL;
	for (int i = 0; i < cnt; i++) {
		if (!iov[i].iov_len)
			continue;
		long r = off < 0 ? rw(fd, iov[i].iov_base, iov[i].iov_len, writing)
				 : writing ? lx_pwrite64(fd, iov[i].iov_base, iov[i].iov_len, off + total)
					   : lx_pread64(fd, iov[i].iov_base, iov[i].iov_len, off + total);
		if (r < 0)
			return total ? total : r;
		total += r;
		if ((size_t)r < iov[i].iov_len)
			break;
	}
	return total;
}

long lx_readv(int fd, const struct iovec *iov, int cnt)
{
	return rwv(fd, iov, cnt, -1, false);
}

long lx_writev(int fd, const struct iovec *iov, int cnt)
{
	return rwv(fd, iov, cnt, -1, true);
}

long lx_preadv(int fd, const struct iovec *iov, int cnt, off_t off)
{
	return off < 0 ? -EINVAL : rwv(fd, iov, cnt, off, false);
}

long lx_pwritev(int fd, const struct iovec *iov, int cnt, off_t off)
{
	return off < 0 ? -EINVAL : rwv(fd, iov, cnt, off, true);
}

long lx_lseek(int fd, off_t off, int whence)
{
	struct ofile *of = fd_get(fd);
	struct stat st;
	long r = 0;

	if (!of)
		return -EBADF;
	/* The server's position, if it keeps one. */
	if (of->type == OF_FILE) {
		struct ipc_msg m = { .tag = FILE_SEEK, .w = { off, whence } };
		r = ipc_rpc(of->handle, &m);
		if (r >= 0) {
			LOCK(of->lock);
			of->offset = r;
			UNLOCK(of->lock);
		}
		if (r >= 0 || r == -ESPIPE) {
			of_put(of);
			return r;
		}
		r = 0;          /* (it keeps none, or refused: ours, which says why) */
	}
	LOCK(of->lock);
	switch (whence) {
	case SEEK_SET:
		break;
	case SEEK_CUR:
		off += of->offset;
		break;
	case SEEK_END:
		if ((r = of_stat(of, &st)) == 0)
			off += st.st_size;
		break;
	default:
		r = -EINVAL;
	}
	if (r == 0 && off < 0)
		r = -EINVAL;
	if (r == 0)
		r = of->offset = off;
	UNLOCK(of->lock);
	of_put(of);
	return r;
}

long lx_fstat(int fd, struct stat *st)
{
	struct ofile *of = fd_get(fd);
	if (!of)
		return -EBADF;
	long r = of_stat(of, st);
	of_put(of);
	return r;
}

long lx_ftruncate(int fd, off_t len)
{
	struct ofile *of = fd_get(fd);
	long r;

	if (!of)
		return -EBADF;
	if (len < 0) {
		r = -EINVAL;
	} else if (of->type == OF_MEMOBJ) {
		r = memfd_truncate(of, len);
	} else if (of->type != OF_FILE || (of_flags(of) & O_ACCMODE) == O_RDONLY) {
		r = -EINVAL;
	} else {
		struct ipc_msg m = { .tag = FILE_TRUNCATE, .w = { len } };
		r = ipc_rpc(of->handle, &m);
	}
	of_put(of);
	return r;
}

/*
 * fallocate (posix_fallocate): only making a file longer (mode 0), with
 * no space set aside for it on the disk.  FALLOC_FL_KEEP_SIZE has
 * nothing to do; punching holes and the like are not done.
 */
long lx_fallocate(int fd, int mode, off_t off, off_t len)
{
	struct ofile *of = fd_get(fd);
	struct stat st;
	long r;

	if (!of)
		return -EBADF;
	if (off < 0 || len <= 0 || off > INT64_MAX - len)
		r = -EINVAL;
	else if (mode & ~FALLOC_FL_KEEP_SIZE)
		r = -EOPNOTSUPP;
	else if ((of_flags(of) & O_ACCMODE) == O_RDONLY)
		r = -EBADF;
	else if (of->type == OF_MEMOBJ)
		r = memfd_allocate(of, mode, off, len);
	else if (of->type != OF_FILE)
		r = -ENODEV;
	else if ((r = of_stat(of, &st)) < 0)
		;
	else if (S_ISFIFO(st.st_mode) || S_ISSOCK(st.st_mode))
		r = -ESPIPE;
	else if (!S_ISREG(st.st_mode))
		r = -ENODEV;
	else if (mode || off + len <= st.st_size)
		r = 0;
	else
		r = ipc_rpc(of->handle, &(struct ipc_msg){ .tag = FILE_TRUNCATE, .w = { off + len } });
	of_put(of);
	return r;
}

/* ------------------------------------------------------------ locks */

/*
 * A FILE_LOCK request (IO_LOCK_* op, type, range) on an open file.  A
 * server that keeps no locks (a pipe's, a terminal's) has nothing that
 * others could lock either: there, every lock is free and granted.
 */
static long file_lock(struct ofile *of, unsigned op, int type, uint64_t start, uint64_t len,
		      struct ipc_msg *m)
{
	*m = (struct ipc_msg){ .tag = FILE_LOCK, .w = { op, type, start, len } };
	long r = of->type == OF_FILE ? ipc_rpc(of->handle, m) : -ENOSYS;
	if (r == -ENOSYS) {
		m->w[1] = IO_LOCK_UN;
		r = 0;
	}
	return r;
}

/* fcntl's F_GETLK, F_SETLK, F_SETLKW, and their F_OFD_ forms (whole-file owners). */
long lx_fcntl_lock(int fd, int cmd, struct flock *fl)
{
	struct ofile *of = fd_get(fd);
	struct ipc_msg m = { 0 };
	struct stat st;
	bool ofd = cmd == F_OFD_GETLK || cmd == F_OFD_SETLK || cmd == F_OFD_SETLKW;
	unsigned op = cmd == F_GETLK || cmd == F_OFD_GETLK ? IO_LOCK_GET :
		      cmd == F_SETLK || cmd == F_OFD_SETLK ? IO_LOCK_SET : IO_LOCK_WAIT;
	long r = 0;
	off_t base = 0;

	if (!of)
		return -EBADF;
	if (fl->l_whence == SEEK_CUR)
		base = of->offset;
	else if (fl->l_whence == SEEK_END)
		r = of_stat(of, &st), base = st.st_size;
	else if (fl->l_whence != SEEK_SET)
		r = -EINVAL;
	off_t start = base + fl->l_start, len = fl->l_len;
	if (len < 0) {
		start += len;
		len = -len;
	}
	if (r == 0 && (start < 0 || (ofd && fl->l_pid != 0)))
		r = -EINVAL;
	if (r == 0 && !ofd && op != IO_LOCK_GET)
		__atomic_store_n(&posix_locks, true, __ATOMIC_RELAXED);
	if (r == 0)
		r = file_lock(of, op | (ofd ? IO_LOCK_FILE : 0), fl->l_type, start, len, &m);
	if (r >= 0 && op == IO_LOCK_GET) {
		fl->l_type = m.w[1];
		if (m.w[1] != IO_LOCK_UN) {
			fl->l_whence = SEEK_SET;
			fl->l_start = m.w[2];
			fl->l_len = m.w[3];
			fl->l_pid = ofd ? -1 : r;
		}
		r = 0;
	}
	of_put(of);
	return r;
}

/* flock: a whole-file lock of the open file. */
long lx_flock(int fd, int how)
{
	struct ofile *of = fd_get(fd);
	struct ipc_msg m;
	int what = how & ~LOCK_NB;
	int type = what == LOCK_SH ? IO_LOCK_RD : what == LOCK_EX ? IO_LOCK_WR : IO_LOCK_UN;

	if (!of)
		return -EBADF;
	long r = what != LOCK_SH && what != LOCK_EX && what != LOCK_UN ? -EINVAL :
		 file_lock(of, IO_LOCK_FILE | (how & LOCK_NB || what == LOCK_UN ? IO_LOCK_SET :
					      IO_LOCK_WAIT), type, 0, 0, &m);
	of_put(of);
	return r;
}

long lx_fsync(int fd)
{
	struct ofile *of = fd_get(fd);
	long r = 0;

	if (!of)
		return -EBADF;
	if (of->type == OF_FILE) {
		struct ipc_msg m = { .tag = FILE_SYNC };
		r = ipc_rpc(of->handle, &m);
		if (r == -ENOSYS || r == -EINVAL)
			r = 0;          /* nothing to write back */
	}
	of_put(of);
	return r;
}

/*
 * Directory entries, as Linux's struct dirent (the C library's).  The
 * server's are smaller (struct io_dirent), so it is asked for no more
 * than will fit once converted.  The offset is the server's cookie for
 * the next batch, which is every entry's d_off.
 */
long lx_getdents64(int fd, void *buf, size_t n)
{
	struct ofile *of = fd_get(fd);
	char tmp[4096] __attribute__((aligned(8)));
	long r;

	if (!of)
		return -EBADF;
	if (of->type != OF_FILE) {
		of_put(of);
		return -ENOTDIR;
	}
	size_t ask = n / 3 * 2 < sizeof(tmp) ? n / 3 * 2 : sizeof(tmp);
	LOCK(of->lock);
	struct ipc_msg m = { .tag = FILE_READDIR, .w = { of->offset, ask },
			     .rbuf = tmp, .rmax = ask };
	r = ipc_rpc(of->handle, &m);
	if (r >= 0 && (m.tag & IPC_TAG_TRUNCATED))
		r = -EIO;               /* the server ignored our limit */
	if (r >= 0) {
		size_t in = 0, out = 0;
		while (in + sizeof(struct io_dirent) <= m.rlen) {
			const struct io_dirent *e = (const void *)(tmp + in);
			size_t len = (offsetof(struct dirent, d_name) + e->namelen + 1 + 7) & ~7ul;
			if (e->reclen == 0 || out + len > n)
				break;  /* (cannot happen: we asked for little enough) */
			struct dirent *d = (void *)((char *)buf + out);
			d->d_ino = e->ino;
			d->d_off = m.w[1];
			d->d_reclen = len;
			d->d_type = e->type;
			memcpy(d->d_name, e->name, e->namelen);
			d->d_name[e->namelen] = '\0';
			in += e->reclen;
			out += len;
		}
		if (out == 0 && m.rlen > 0)
			r = -EINVAL;    /* buf too small for even one */
		else {
			of->offset = m.w[1];
			r = out;
		}
	}
	UNLOCK(of->lock);
	of_put(of);
	return r;
}

/* ------------------------------------------------------------ ioctl */

static long tty_ioctl(struct ofile *of, uint64_t req, uint64_t a, uint64_t b, struct ipc_msg *m)
{
	if (of->type != OF_FILE)
		return -ENOTTY;
	*m = (struct ipc_msg){ .tag = FILE_IOCTL, .w = { req, a, b } };
	long r = ipc_rpc(of->handle, m);
	return r == -EINVAL || r == -ENOSYS ? -ENOTTY : r;
}

/*
 * A terminal is cooked (line editing, echo, ^C) or raw; struct termios
 * says so with ICANON and ECHO, cooked with both.  What was last set
 * is told back.  Its output's newlines are \r\n (OPOST and ONLCR) but
 * for a program that turned that off (cfmakeraw, curses' nonl), which
 * the terminal keeps.
 */
static long tc_get(struct ofile *of, struct termios *t)
{
	struct ipc_msg m;
	long r = tty_ioctl(of, IOCTL_TTY_SIZE, 0, 0, &m);       /* (a terminal?) */
	if (r < 0)
		return r;
	*t = (struct termios){
		.c_iflag = ICRNL | IXON, .c_oflag = OPOST | ONLCR, .c_cflag = CS8 | CREAD | B38400,
		.c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | IEXTEN,
		.c_cc = { [VINTR] = 3, [VQUIT] = 28, [VERASE] = 127, [VKILL] = 21, [VEOF] = 4,
			  [VMIN] = 1, [VSUSP] = 26, [VWERASE] = 23 },
		.__c_ispeed = B38400, .__c_ospeed = B38400,
	};
	if (m.w[3] & TTY_NO_ONLCR)
		t->c_oflag = 0;
	if (of_flags(of) & O_TTY_RAW) {
		t->c_iflag &= ~(ICRNL | IXON);
		t->c_lflag &= ~(ICANON | ECHO | ECHOE | ECHOK | ISIG | IEXTEN);
	}
	return 0;
}

static long tc_set(struct ofile *of, const struct termios *t)
{
	struct ipc_msg m;
	bool raw = !(t->c_lflag & ICANON) || !(t->c_lflag & ECHO);
	long r = tty_ioctl(of, IOCTL_TTY_RAW, raw, 0, &m);
	if (r == 0)
		of_change_flags(of, O_TTY_RAW, raw ? O_TTY_RAW : 0);
	/* (A server from before IOCTL_TTY_ONLCR: always \r\n.) */
	if (r == 0)
		tty_ioctl(of, IOCTL_TTY_ONLCR, (t->c_oflag & (OPOST | ONLCR)) == (OPOST | ONLCR),
			  0, &m);
	return r;
}

/*
 * TIOCSCTTY: the terminal on fd is ours, as a session's: at /dev/tty in
 * a namespace of our own, layered on the one we had (what login does
 * for a session, auth_session), and our process group in its
 * foreground.  There is no controlling terminal in the kernel; this is
 * what one is for, to programs that open /dev/tty (forkpty's child, a
 * terminal multiplexer's shell) or wait to be in the foreground (an
 * interactive bash).
 */
static long set_ctty(int fd, struct ofile *of)
{
	struct ipc_msg m;
	int ns = ns_fork();
	if (ns < 0 || ns_set(ns) < 0 || vfs_mount_file("/dev/tty", fd, "terminal") < 0)
		return -errno;
	return tty_ioctl(of, IOCTL_TTY_SETPGRP, lx_getpgid(0), 0, &m);
}

long lx_ioctl(int fd, unsigned long req, long arg)
{
	struct ofile *of = fd_get(fd);
	struct ipc_msg m;
	long r;

	if (!of)
		return -EBADF;
	req = (uint32_t)req;            /* (an int to musl, so sign extended: as Linux, unsigned) */
	switch (req) {
	case TCGETS:
		r = tc_get(of, (struct termios *)arg);
		break;
	case TCSETS:
	case TCSETSW:
	case TCSETSF:
		r = tc_set(of, (const struct termios *)arg);
		break;
	case TIOCGWINSZ:
		r = tty_ioctl(of, IOCTL_TTY_SIZE, 0, 0, &m);
		if (r == 0)
			*(struct winsize *)arg = (struct winsize){ .ws_col = m.w[1], .ws_row = m.w[2] };
		break;
	case TIOCSWINSZ: {
		const struct winsize *ws = (const void *)arg;
		r = tty_ioctl(of, IOCTL_TTY_SETSIZE, ws->ws_col, ws->ws_row, &m);
		break;
	}
	case TIOCGPGRP:
		r = tty_ioctl(of, IOCTL_TTY_GETPGRP, 0, 0, &m);
		if (r == 0)
			*(int *)arg = m.w[1];
		break;
	case TIOCSPGRP:
		r = tty_ioctl(of, IOCTL_TTY_SETPGRP, *(const int *)arg, 0, &m);
		break;
	case TCFLSH:
	case TCXONC:
	case TCSBRK:
	case TIOCNOTTY:
		r = tty_ioctl(of, IOCTL_TTY_SIZE, 0, 0, &m) < 0 ? -ENOTTY : 0;   /* (nothing to do) */
		break;
	case TIOCSCTTY:
		r = tty_ioctl(of, IOCTL_TTY_SIZE, 0, 0, &m) < 0 ? -ENOTTY : set_ctty(fd, of);
		break;
	case FIONBIO:
		of_change_flags(of, O_NONBLOCK, *(const int *)arg ? O_NONBLOCK : 0);
		r = 0;
		break;
	case EVIOCGRAB:
	case EVIOCREVOKE:
	case SNDRV_PCM_IOCTL_PAUSE:
		/* (Their int is the argument itself, as on Linux: sent as an _IO's.) */
		r = ioc_ioctl(of, _IO(_IOC_TYPE(req), _IOC_NR(req)), (void *)arg);
		break;
	case SNDRV_PCM_IOCTL_LINK:
		r = -ENOSYS;            /* (no streams started together) */
		break;
	default:
		r = ioc_device(req) ? ioc_ioctl(of, req, (void *)arg) : -ENOTTY;
	}
	of_put(of);
	return r;
}

/* ------------------------------------------------------------ pipes */

/* A pair of new files from a server's request (PIPE_*, PTY_*): their descriptors. */
long open_pair(int server, uint32_t create, uint32_t other, unsigned flags0, unsigned flags1,
	       int fds[2], int flags)
{
	struct ipc_msg m = { .tag = create };
	long r = ipc_rpc(server, &m);

	if (r < 0)
		return r;
	int h0 = m.w[3];
	m = (struct ipc_msg){ .tag = other };
	if ((r = ipc_rpc(h0, &m)) < 0) {
		file_close(h0);
		return r;
	}
	int h1 = m.w[3];
	unsigned st = flags & O_NONBLOCK;
	int a = fd_install(of_new(OF_FILE, h0, flags0 | st), 0, flags & O_CLOEXEC);
	if (a < 0) {
		file_close(h1);
		return a;
	}
	int b = fd_install(of_new(OF_FILE, h1, flags1 | st), 0, flags & O_CLOEXEC);
	if (b < 0) {
		lx_close(a);
		return b;
	}
	fds[0] = a;
	fds[1] = b;
	return 0;
}

static int pipe_server;                 /* (pipes and eventfds) */

long lx_pipe2(int fds[2], int flags)
{
	long r;

	if (flags & ~(O_CLOEXEC | O_NONBLOCK))
		return -EINVAL;
	for (bool again = false;; again = true) {
		int h = ns_service(&pipe_server, "pipe", true);
		if (h < 0)
			return h;
		r = open_pair(h, PIPE_CREATE, PIPE_WRITER, O_RDONLY, O_WRONLY, fds, flags);
		if (r != -EPIPE || again || !ns_service_lost(&pipe_server, h, "pipe"))
			return r;
	}
}

/*
 * An eventfd is the pipe server's (PIPE_EVENTFD), a file like a pipe's
 * end: so it can be shared, as Linux's are, with a forked child (the
 * same counter), with spawned programs, and over local sockets.  Reads
 * and writes are calls to the server.
 */
long lx_eventfd2(unsigned value, int flags)
{
	if (flags & ~(EFD_SEMAPHORE | EFD_CLOEXEC | EFD_NONBLOCK))
		return -EINVAL;
	for (bool again = false;; again = true) {
		int h = ns_service(&pipe_server, "pipe", true);
		if (h < 0)
			return h;
		struct ipc_msg m = { .tag = PIPE_EVENTFD,
				     .w = { value, flags & EFD_SEMAPHORE ? PIPE_EVENT_SEMAPHORE : 0 } };
		long r = ipc_rpc(h, &m);
		if (r == -EPIPE && !again && ns_service_lost(&pipe_server, h, "pipe"))
			continue;
		if (r < 0)
			return r;
		struct ofile *of = of_new(OF_FILE, m.w[3], O_RDWR | (flags & EFD_NONBLOCK ? O_NONBLOCK : 0));
		if (!of) {
			file_close(m.w[3]);
			return -ENOMEM;
		}
		return fd_install(of, 0, flags & EFD_CLOEXEC);
	}
}

long lx_eventfd(unsigned value)
{
	return lx_eventfd2(value, 0);
}
