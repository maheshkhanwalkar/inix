/*
 * libc's file descriptor table.  A descriptor is a libc object: a
 * handle to the server implementing the file plus the state the POSIX
 * interface needs (offset, flags).  read() and write() turn into IPC
 * calls on the handle.  FD_KLOG descriptors write to the kernel log and
 * exist so the earliest processes can print before any server runs.
 */
#ifndef _LIBC_FD_H_
#define _LIBC_FD_H_

#include <sys/types.h>

#define FD_MAX 64

enum fd_type {
	FD_FREE,
	FD_KLOG,        /* write only: the kernel log/console */
	FD_FILE,        /* a file served over IPC */
};

struct fd {
	enum fd_type type;
	int handle;
	unsigned flags;
	off_t offset;
};

extern struct fd __fds[FD_MAX];

struct fd *__fd_get(int fd);
int __fd_alloc(int min);

#endif
