/*
 * libc's file descriptors.
 *
 * As in Unix, descriptors point to open file objects, which dup() shares
 * and which carry the offset.  An open file is a handle to the server
 * implementing it; read() and write() become IPC calls on that handle.
 * Kernel log files exist so that the first process can print before any
 * server runs.
 */
#ifndef _LIBC_FD_H_
#define _LIBC_FD_H_

#include <sys/types.h>

struct epoll;

#define FD_MAX 64

enum ofile_type {
	OF_KLOG = 1,            /* write only: the kernel log */
	OF_FILE = 2,            /* served over IPC */
	OF_EPOLL = 3,           /* an epoll instance (sys/poll.c); handle: its endpoint */
	OF_MEMOBJ = 4,          /* memfd_create (sys/mman.c); handle: the object, 0: none yet */
	OF_PROC = 5,            /* proc_fd (gen/spawn.c); handle: the process */
};

struct ofile {
	enum ofile_type type;
	int handle;
	struct epoll *epoll;    /* OF_EPOLL */
	unsigned flags;         /* O_* | OF_* */
	off_t offset;
	int refs;               /* descriptors pointing here */
};

extern struct ofile *__fd_table[FD_MAX];
extern int __ns_handle, __boot_handle;
extern char __cwd[];

struct ofile *__fd_get(int fd);
int __fd_install(struct ofile *of, int min);
struct ofile *__ofile_new(enum ofile_type type, int handle, unsigned flags);
void __fd_close_all(void);
int __vfs_handle(void);
int __abspath(const char *path, char *out);   /* out: PATH_MAX bytes */
long __seterr(long r);                         /* r < 0: errno = -r, return -1 */
void __epoll_free(struct epoll *e);
int __memfd_truncate(struct ofile *of, off_t len);

/* Read a whole file into malloc'ed memory (spawn.c). */
int __read_file(const char *path, void **data, size_t *len);

#endif
