/*
 * fork: the kernel's (kern_fork.c), a copy of this process that shares
 * its memory copy-on-write and has the same handles, so the same
 * descriptors; and what libc keeps of its own that must be right in the
 * copy, which has only the thread that forked.
 *
 * musl's fork (lib/libc/musl/process/fork.c) takes its locks around
 * _Fork, whose system call (SYS_fork, or clone on aarch64) is lx_fork;
 * __inix_atfork comes first and last around those: -1 before, then 0 in
 * the parent, 1 in the child (as musl's own __fork_handler).
 *
 * The parent keeps a handle to the child, as to those posix_spawn
 * starts (proc.c), until waitpid reports its exit.
 */
#include <errno.h>
#include <inix/sys.h>
#include "fd.h"
#include "lx.h"

void __inix_atfork(int who)
{
	if (who < 0) {
		child_atfork(-1);
		fd_atfork(-1);
	} else if (who == 0) {
		fd_atfork(0);
	} else {
		fd_atfork(1);
		child_atfork(1);
		ghosts_forget();
	}
}

long lx_fork(void)
{
	int pid;

	if (!child_atfork(-1))
		return -EAGAIN;         /* (no memory for the parent to keep it) */
	long h = sys_fork(0, &pid);
	if (h <= 0)
		return h;               /* (0: the child) */
	child_add_forked(pid, h);
	return pid;
}
