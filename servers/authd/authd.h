/* What authd.c and sudo.c share. */
#ifndef _AUTHD_H_
#define _AUTHD_H_

#include <pwd.h>
#include <inix/ipc.h>
#include <inix/sys/ucred.h>

/* Does the password match the user's?  Locked and unknown users never do. */
bool password_ok(const char *user, const char *password);

/*
 * Slowing guessing down (see authd.c).  May caller not check user's
 * password now?  refuse() answers a wrong guess, or one made while
 * barred: it bars caller for a while, and returns SERVER_DEFER to have
 * the refusal (EACCES) sent at the end of it.
 */
bool guess_barred(uid_t caller, const char *user);
long refuse(uint64_t token, uid_t caller, const char *user);

/* The credentials of user pw: their user id, group and groups. */
void user_cred(const struct passwd *pw, struct cred *cr);

/* AUTH_SUDO_*, from the caller cr (whose process id is pid). */
long sudo_request(struct ipc_msg *req, char *buf, const struct cred *cr, int pid,
		  struct ipc_msg *reply);

#endif
