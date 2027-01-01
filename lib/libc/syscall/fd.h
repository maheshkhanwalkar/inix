/*
 * Inix's system interface under musl (see dispatch.c): what its files
 * share.
 *
 * File descriptors are kept here, in the process, as in Unix they are
 * kept in the kernel: a descriptor points to an open file object, which
 * dup() shares and which carries the offset and the status flags.  An
 * open file is mostly a handle to the server implementing it (OF_FILE),
 * and reads and writes become IPC calls on that handle.  Kernel log
 * files write lines to the kernel's message buffer, through a log
 * handle: the system's servers and drivers have them, from init.
 *
 * Threads may use and close descriptors at once: a caller gets an open
 * file with a reference (fd_get) and gives it back (of_put), so a file
 * closed meanwhile goes only when the last user is done with it.
 */
#ifndef _LIBC_SYSCALL_FD_H_
#define _LIBC_SYSCALL_FD_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define FD_MAX 1024

void fd_set_limit(uint64_t cur);        /* RLIMIT_NOFILE's soft limit is now cur */

enum of_type {
	OF_KLOG = 1,            /* write only: the kernel log; handle: a log handle */
	OF_FILE = 2,            /* served over IPC (files, pipes, terminals, sockets) */
	OF_EPOLL = 3,           /* an epoll instance (epoll.c); handle: its endpoint */
	OF_MEMOBJ = 4,          /* memfd_create (mem.c); handle: the object, 0: none yet
				   (changed atomically: it is made at the first use) */
	OF_PROC = 5,            /* a process (proc.c); handle: the process */
	OF_TIMER = 7,           /* timerfd (fdobj.c); handle: 0; obj: its kernel timer */
	OF_SIGNAL = 8,          /* signalfd (fdobj.c); handle: 0; obj: its signals */
	OF_INOTIFY = 9,         /* an inotify instance (notify.c); handle: 0 */
};

struct epoll;
struct fdobj;
struct notify;

struct ofile {
	enum of_type type;
	int handle;
	int pid;                /* OF_PROC: the process, if a pidfd (proc.c); else 0 */
	unsigned flags;         /* O_ACCMODE and the status flags (O_APPEND, O_NONBLOCK) */
	off_t offset;
	volatile int lock[1];   /* for offset (OF_KLOG: for line) */
	volatile int refs;      /* descriptors and callers using it */
	uint64_t serial;        /* which open this is: never reused (epoll.c) */
	char *path;             /* what it was opened as (absolute), or NULL */
	int family;             /* a socket's AF_* (socket.c), 0: not known yet */
	int regular;            /* OF_FILE: 1 a regular file, -1 not, 0 not known yet (io.c) */
	unsigned seals;         /* OF_MEMOBJ: F_SEAL_* (mem.c) */
	size_t ioc_unit;        /* OF_FILE: a device's unit (an audio frame's bytes; ioctl.c) */
	struct epoll *epoll;    /* OF_EPOLL */
	struct fdobj *obj;      /* OF_TIMER, OF_SIGNAL */
	struct notify *notify;  /* OF_INOTIFY */
	int pri;                /* OF_KLOG: the lines' LOG_* facility and level */
	char *line;             /* ... a line begun, not yet written (NULL: none yet) */
	size_t line_len;
};

/* of->flags: a terminal set raw (io.c), not a Linux flag. */
#define O_TTY_RAW 0x40000000

/*
 * The status flags change while other threads may use the file (fcntl's
 * F_SETFL, FIONBIO, a terminal set raw): once the file is shared, its
 * flags are read and changed atomically, with these.
 */
static inline unsigned of_flags(const struct ofile *of)
{
	return __atomic_load_n(&of->flags, __ATOMIC_RELAXED);
}

static inline void of_change_flags(struct ofile *of, unsigned clear, unsigned set)
{
	unsigned old = of_flags(of);
	while (!__atomic_compare_exchange_n(&of->flags, &old, (old & ~clear) | set, true,
					    __ATOMIC_RELAXED, __ATOMIC_RELAXED))
		continue;               /* (old is updated: try again) */
}

/* fd.c */
struct ofile *of_new(enum of_type type, int handle, unsigned flags);
struct ofile *of_new_klog(int log, int fd);     /* (stdout's lines are info, stderr's err) */
void of_put(struct ofile *of);
struct ofile *fd_get(int fd);           /* with a reference, or NULL */
int fd_install(struct ofile *of, int min, bool cloexec);   /* takes over of's reference */
int fd_install_at(struct ofile *of, int fd, bool cloexec);
void fd_close_exec(void);               /* close those marked close-on-exec */
void fd_close_all(void);                /* (exiting: servers let go of our files) */
bool fd_cloexec(int fd);
/* vfork.c's: a vfork child's own table, and what the parent does when it is done. */
struct fd_vfork;
struct fd_vfork *fd_vfork_new(void);
void fd_vfork_done(struct fd_vfork *v);
struct fd_vfork *vfork_fds(void);       /* (vfork.c) the child's, if we are one */

/* path.c */
int vfs_handle(void);
long abspath(int dirfd, const char *path, char *out);  /* out: PATH_MAX bytes */
int path_open_handle(const char *path, int flags);     /* a file's handle, or -errno */
extern char __cwd[];

/* io.c */
struct stat;
struct io_stat;
long file_close(int handle);            /* FILE_CLOSE, then the handle */
void stat_from_io(struct stat *st, const struct io_stat *io);
long of_stat(struct ofile *of, struct stat *st);
void klog_flush(struct ofile *of);      /* write the line begun, if any */
long open_pair(int server, uint32_t create, uint32_t other, unsigned flags0, unsigned flags1,
	       int fds[2], int flags);
long lx_close(int fd);

/* proc.c */
long proc_read(struct ofile *of, void *buf, size_t n);

/* start.c */
extern int __ns_handle, __boot_handle;
extern int __log_handle;                /* (syslog.c) */

/* epoll.c, mem.c */
void epoll_free(struct epoll *e);
void epoll_atfork(struct ofile *of);    /* fork's child: of's set, or (NULL) poll's */
int poll_endpoint(void);                /* the thread's endpoint for waiting, or -errno */
long wait_readable(struct ofile *of);   /* until of is readable (or a signal: -EINTR) */

/* notify.c: inotify */
long notify_read(struct ofile *of, void *buf, size_t n);
unsigned notify_poll(struct ofile *of, unsigned events, uint64_t bits, uint64_t id, int ep);
void notify_free(struct ofile *of);
void notify_atfork(struct ofile *of);   /* fork's child: its lock, no pollers */

/* fdobj.c: timerfd, signalfd */
long fdobj_read(struct ofile *of, void *buf, size_t n);
long fdobj_write(struct ofile *of, const void *buf, size_t n);
unsigned fdobj_poll(struct ofile *of, unsigned events, uint64_t bits, int ep);
void fdobj_free(struct ofile *of);

/* mem.c: memfds */
long memfd_truncate(struct ofile *of, off_t len);
long memfd_allocate(struct ofile *of, int mode, off_t off, off_t len);
long memfd_rw(struct ofile *of, void *buf, size_t n, off_t *off, bool writing);
long memfd_seals(struct ofile *of, int cmd, unsigned seals);
long ioc_ioctl(struct ofile *of, unsigned long req, void *arg);   /* ioctl.c */
bool ioc_device(unsigned long req);    /* ... one of the interfaces drivers serve */

#endif
