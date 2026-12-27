/* Arguments of SYS_spawn (the kernel/user ABI). */
#ifndef _SYS_SPAWN_H_
#define _SYS_SPAWN_H_

#include <stddef.h>
#include <stdint.h>
#include "rlimit.h"
#include "ucred.h"

#define SPAWN_DRIVER      0x1   /* driver rights: DMA memory, boot information
				   (requires them ourselves; device access
				   comes from device resources instead) */
#define SPAWN_SETPGID     0x2   /* put the child in process group 'pgid' */
#define SPAWN_ISOLATE     0x4   /* in a new process domain, nested in ours
				   (<sys/proc.h>): it sees only its own */
#define SPAWN_CLOCK       0x8   /* may change the time of day (<sys/clock.h>);
				   requires it ourselves */
#define SPAWN_EXEC        0x10  /* exec: not a new process, but the caller,
				   which becomes the program (alone) */
#define SPAWN_MAX_HANDLES 64

/*
 * fork's flags.  FORK_VFORK: the child shares our memory (no copy at
 * all), and the calling thread waits until the child has exec'd or
 * exited.  What the child may do with our memory meanwhile is vfork's
 * rule: little.
 */
#define FORK_VFORK        0x1
/* The most of argv, envp and the descriptors a process may be given: as
 * Linux's ARG_MAX is in practice (a quarter of its 8 MiB stack), for the
 * shells of configure scripts, whose subshells are given all their state. */
#define SPAWN_MAX_STARTUP (2 * 1024 * 1024)

/* Thread priorities (lower is more urgent); below DEFAULT needs SPAWN_DRIVER rights. */
#define SPAWN_PRIO_DRIVER   8
#define SPAWN_PRIO_SERVER   12
#define SPAWN_PRIO_DEFAULT  16

/*
 * The new process gets copies of 'handles' in its handle slots 1..n, and
 * 'startup' (opaque to the kernel: libc puts argv, envp and the file
 * descriptor table there) copied to the top of its stack.  The entry
 * point is called with a pointer to that copy and its length.
 */
struct spawn_args {
	const char *name;
	const void *startup;
	size_t startup_len;
	const int *handles;
	int nhandles;
	unsigned flags;
	int priority;           /* 0 = default: ours if it is less urgent than DEFAULT, else DEFAULT */
	int pgid;               /* SPAWN_SETPGID: 0 = a new group (the child's pid),
				   else an existing group; otherwise ours */
	const struct cred *cred;   /* the child's credentials (root only); NULL: ours */
	int pid;                /* out: the child's process id */
	const struct domain_limits *limits;     /* SPAWN_ISOLATE: the new domain's
						   (<sys/rlimit.h>); NULL: none */
};

#endif
