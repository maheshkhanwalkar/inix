/*
 * Process credentials: who a process acts for.
 *
 * Every process has a user id, a group id and supplementary groups,
 * inherited from the process that spawned it, and the process domain
 * it is in (<sys/proc.h>), which the kernel keeps: 0 is the system's.
 * Root (user id 0) may change its own (SYS_setcred); the machine's root,
 * root in domain 0 (cred_is_root), may also change those of a process
 * calling it (SYS_ipc_setcred) and restart the machine (SYS_reboot).
 * The kernel checks nothing else against them: servers ask who is
 * calling (SYS_ipc_cred) and decide, asking cred_is_root where root
 * may do what others may not.
 *
 * They also say whom what a process has is charged to, where a server
 * shares its tables out among users (<inix/server.h>): the user, in
 * domain 0; in a domain, the user outside who made it (with jails in
 * it), as no user in it can be told from another, or from that one,
 * there.  A domain the machine's root made is charged as itself
 * (CHARGED_DOMAIN and its id), as root may make as many as it likes.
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
	uint32_t domain;                /* the process domain (the kernel's to set) */
	uint32_t charged;               /* who is charged for it (the kernel's to set) */
	uint32_t groups[CRED_NGROUPS];
};

#define CHARGED_DOMAIN  0x80000000u     /* charged: a domain's id, not a user's */

/* The machine's root: root, and not confined to a domain (SPAWN_ISOLATE). */
static inline int cred_is_root(const struct cred *cr)
{
	return cr->uid == 0 && cr->domain == 0;
}

#endif
