/*
 * Process credentials: who a process acts for.
 *
 * Every process has a user id, a group id and supplementary groups,
 * inherited from the process that spawned it.  Only root (user id 0)
 * may change its own (SYS_setcred), or those of a process calling it
 * (SYS_ipc_setcred), and restart the machine (SYS_reboot).  The kernel
 * checks nothing else against them: servers ask who is calling
 * (SYS_ipc_cred) and decide.
 */
#ifndef _SYS_UCRED_H_
#define _SYS_UCRED_H_

#include <stdint.h>

#define CRED_NGROUPS 16          /* supplementary groups at most */
#ifndef NGROUPS_MAX
#define NGROUPS_MAX CRED_NGROUPS
#endif

/* (Not Linux's struct ucred, of a socket's peer.) */
struct cred {
	uint32_t uid;
	uint32_t gid;
	uint32_t ngroups;               /* supplementary groups in use */
	uint32_t groups[CRED_NGROUPS];
};

#endif
