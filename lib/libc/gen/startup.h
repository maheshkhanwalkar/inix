/*
 * The startup block: what a parent passes to its child through
 * SYS_spawn (see <sys/spawn.h>).  The kernel copies it verbatim to the
 * top of the child's stack; only libc interprets it.
 *
 *   struct startup_hdr
 *   struct startup_fd    fds[nfds]
 *   uint32_t             argv[argc], envp[envc]   (offsets of strings)
 *   char                 strings[]                (and the cwd)
 *
 * All offsets are relative to the start of the block, so it can be
 * built anywhere and moved without fixups.  Handle numbers are the
 * child's.
 */
#ifndef _LIBC_STARTUP_H_
#define _LIBC_STARTUP_H_

#include <stdint.h>

#define STARTUP_MAGIC 0x32505453u   /* "STP2" */

struct startup_hdr {
	uint32_t magic;
	uint32_t argc;
	uint32_t envc;
	uint32_t nfds;
	int32_t ns;             /* handle to the name service, or 0 */
	int32_t boot;           /* handle to announce ourselves on (servers), or 0 */
	uint32_t cwd;           /* offset of the working directory */
	uint32_t reserved;
};

/* An open file descriptor handed down to the child. */
struct startup_fd {
	int32_t fd;
	int32_t handle;         /* 0 for the kernel log */
	uint32_t flags;         /* O_* */
	uint32_t type;          /* enum ofile_type in fd.h */
	int64_t offset;
};

#endif
