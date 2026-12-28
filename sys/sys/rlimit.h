/*
 * Resource limits: each process's (rlimits, as POSIX has them), and
 * what the kernel counts to hold them to.  The resources are Linux's
 * numbers, as musl's <sys/resource.h> has them.
 *
 * A process gets its parent's limits, and may lower them, and raise
 * its soft limits up to the hard ones; only root raises a hard limit.
 * The kernel holds a process to:
 *
 *   RLIMIT_CPU     CPU time (s): SIGXCPU at the soft limit, and each
 *                  second after, SIGKILL at the hard one
 *   RLIMIT_AS      bytes of address space (the memory it maps: all of
 *                  it is there, as there is no demand paging)
 *   RLIMIT_STACK   the main thread's stack, as a program starts
 *   RLIMIT_NPROC   threads of its user (each process has one at least),
 *                  as on Linux: a new one past it fails with EAGAIN.
 *                  Not the machine's root.
 *   RLIMIT_CORE    the core dumped as it dies (<sys/core.h>): 0, none
 *                  (the kernel's default); the dumper holds it to it
 *
 * and libc to RLIMIT_NOFILE.  The others are kept, not enforced.
 *
 * A process domain (a jail) may have limits too, on all of the
 * processes in it and in the domains nested in it together: set as it
 * is made (spawn_args.limits, with SPAWN_ISOLATE), not changed after.
 * Every domain it is in holds a process to its limits, so a domain
 * made in a jail is no way out of the jail's.  They hold its root too.
 *
 *   mem        bytes of memory: what processes map of their own (anon
 *              and DMA memory) and the memory objects made in it, each
 *              counted where it was made, for as long as it is
 *   procs      processes (zombies until reaped too); spawn fails with
 *              EAGAIN past it
 *   threads    threads; a new one fails with EAGAIN past it
 *
 * The kernel's own memory for processes (their tables, stacks, handles)
 * is not counted, but processes and threads are, which bounds it.
 */
#ifndef _SYS_RLIMIT_H_
#define _SYS_RLIMIT_H_

#include <stdint.h>

/* (The same as musl's, which may come before or after.) */
#define RLIMIT_CPU     0
#define RLIMIT_FSIZE   1
#define RLIMIT_DATA    2
#define RLIMIT_STACK   3
#define RLIMIT_CORE    4
#define RLIMIT_RSS     5
#define RLIMIT_NPROC   6
#define RLIMIT_NOFILE  7
#define RLIMIT_MEMLOCK 8
#define RLIMIT_AS      9
#define RLIM_INFINITY (~0ULL)
#define KRLIM_NLIMITS  16       /* (musl's RLIM_NLIMITS) */

/* (Linux's struct rlimit, as SYS_rlimit takes it.) */
struct krlimit {
	uint64_t cur, max;
};

/* A domain's limits (0: none), or what it has. */
struct domain_limits {
	uint64_t mem;
	uint32_t procs, threads;
};

/* SYS_domain_info's: our domain's. */
struct domain_info {
	uint32_t id;
	uint32_t pad;
	struct domain_limits limit, used;
};

#endif
