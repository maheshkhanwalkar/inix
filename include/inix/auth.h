/*
 * Users and passwords, through the authentication server (authd).
 * Both return 0, or -1 with errno set (EACCES: wrong user or password).
 */
#ifndef _INIX_AUTH_H_
#define _INIX_AUTH_H_

/*
 * Make the calling process 'user': its user id, group and groups change
 * to theirs.  A password given is checked even for root (login runs as
 * root); root may pass NULL instead.
 */
int auth_become(const char *user, const char *password);

/*
 * The same with the caller's own password, for members of the group
 * wheel (EPERM for others): how sudo works.  Root may pass NULL.
 */
int auth_sudo(const char *user, const char *password);

/* Change a password; root may pass NULL for the old one. */
int auth_passwd(const char *user, const char *old, const char *new);

#endif
