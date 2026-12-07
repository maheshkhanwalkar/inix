/*
 * The startup block: what a parent passes to its child through
 * SYS_spawn (see <sys/spawn.h>).  The kernel copies it verbatim to the
 * top of the child's stack; only libc interprets it.
 *
 *   struct startup_hdr
 *   struct startup_fd    fds[nfds]
 *   uint32_t             argv[argc], envp[envc]   (offsets of strings)
 *   char                 strings[]
 *
 * All offsets are relative to the start of the block, so it can be
 * built anywhere and moved without fixups.
 */
#ifndef _LIBC_STARTUP_H_
#define _LIBC_STARTUP_H_

#include <stdint.h>

#define STARTUP_MAGIC 0x31505453u   /* "STP1" */

struct startup_hdr {
	uint32_t magic;
	uint32_t argc;
	uint32_t envc;
	uint32_t nfds;
};

/* An open file descriptor handed down to the child. */
struct startup_fd {
	int32_t fd;
	int32_t handle;         /* child's handle number (the kernel slot) */
	uint32_t flags;
	uint32_t type;          /* FD_* in fd.h */
};

#endif
