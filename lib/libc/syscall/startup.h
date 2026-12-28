/*
 * The startup block: what a parent passes to its child through
 * SYS_spawn (see <sys/spawn.h>).  The kernel copies it verbatim to the
 * top of the child's stack; only libc interprets it.
 *
 *   struct startup_hdr
 *   struct startup_fd      fds[nfds]
 *   struct startup_handle  handles[nhandles]
 *   uint32_t               argv[argc], envp[envc]   (offsets of strings)
 *   char                   strings[]                (and handle names, the cwd)
 *
 * All offsets are relative to the start of the block, so it can be
 * built anywhere and moved without fixups.  Handle numbers are the
 * child's.
 */
#ifndef _LIBC_STARTUP_H_
#define _LIBC_STARTUP_H_

#include <stdint.h>

#define STARTUP_MAGIC 0x34505453u   /* "STP4" */

/*
 * Where the dynamic linker finds it (lib/libc/ldso): in its auxiliary
 * vector, with its length, as numbers Linux does not use.
 */
#define AT_INIX_STARTUP     0x1000
#define AT_INIX_STARTUP_LEN 0x1001

struct startup_hdr {
	uint32_t magic;
	uint32_t argc;
	uint32_t envc;
	uint32_t nfds;
	uint32_t nhandles;
	uint32_t cwd;           /* offset of the working directory */
	uint32_t pad;
	uint64_t sigign;        /* signals to ignore (bit sig - 1), as exec keeps them */
	uint64_t sigmask;       /* signals to block */
};

/*
 * A handle passed by name (see startup_handle() in <inix/spawn.h>).
 * libc passes "ns", the name service, and "boot", for a server to
 * announce itself on; the parent adds its own.
 */
struct startup_handle {
	uint32_t name;          /* offset of the name */
	int32_t handle;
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
