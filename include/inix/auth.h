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
 * root); root may pass NULL instead.  It gets a fresh namespace too:
 * the system's for root, else one layered on it, so that nothing the
 * one it was arranged follows it (share/doc/namespaces.md).
 */
int auth_become(const char *user, const char *password);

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

#endif
