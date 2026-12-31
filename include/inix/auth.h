/*
 * Users and passwords, through the authentication server (authd).
 * auth_become and auth_passwd return 0, or -1 with errno set (EACCES:
 * wrong user or password).
 */
#ifndef _INIX_AUTH_H_
#define _INIX_AUTH_H_

#include <sys/types.h>

/*
 * Make the calling process 'user': its user id, group and groups change
 * to theirs.  A password given is checked even for root (login runs as
 * root); root may pass NULL instead.  It gets a fresh namespace too,
 * layered on the system's, so that nothing the one it had was arranged
 * to do follows it (share/doc/namespaces.md).
 */
int auth_become(const char *user, const char *password);

/*
 * After auth_become, start a session in the new namespace: the terminal
 * on descriptor 0 (or else 1, or 2) is mounted at /dev/tty, and the
 * user's own tmp directory ($HOME/tmp, made if need be, mode 0700) is
 * bound over /tmp, as Plan 9 binds /usr/$user/tmp, and the resource
 * limits /etc/limits gives the user are set (limits(5)).  What cannot be
 * done (no terminal, no home directory) is left as the system has it.
 * Programs that sudo runs have the system's namespace, and so its /tmp.
 */
void auth_session(void);

/*
 * sudo: have authd run the program at 'path' (absolute) with argv as
 * user, if /etc/sudoers allows it, in directory cwd (NULL: ours) and our
 * process group, with our descriptors 0-2.  password is the caller's
 * own (NULL: none).  Returns a handle to the process, to wait for, and its id in
 * *pid; or -1 with errno: EPERM (not allowed), EAGAIN (a password is
 * needed), EACCES (a wrong one), ESRCH (no such user).
 */
int auth_sudo(const char *user, const char *password, const char *cwd,
	      const char *path, char *const argv[], int *pid);

/* The sudoers rules for the caller, as text: its length, or -1. */
ssize_t auth_sudo_list(char *buf, size_t len);

/* Change a password; root may pass NULL for the old one. */
int auth_passwd(const char *user, const char *old, const char *new);

/*
 * Is password user's?  0 if so; else -1 with errno EACCES (a wrong one,
 * answered after a second, as auth_become's), or EPERM (only root and
 * the user may ask).  Nothing changes: for PAM's checks (pam_inix).
 */
int auth_check(const char *user, const char *password);

#endif
