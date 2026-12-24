/*
 * /etc/sudoers: who may run what, as whom (sudoers.c).
 *
 * The file is read at each request, so a change counts at once.
 */
#ifndef _AUTHD_SUDOERS_H_
#define _AUTHD_SUDOERS_H_

#include <pwd.h>
#include <stdbool.h>
#include <stddef.h>

#define SUDOERS "/etc/sudoers"

enum sudo_verdict {
	SUDO_DENY,              /* no rule allows it */
	SUDO_PASSWD,            /* allowed, with the user's password */
	SUDO_NOPASSWD,          /* allowed without */
};

/*
 * May user 'me' run the program at 'path' with arguments argv[1..] as
 * user 'target'?  path is absolute, as found; argv[0] is not looked at.
 */
enum sudo_verdict sudoers_check(const struct passwd *me, const struct passwd *target,
				const char *path, char *const argv[]);

/*
 * The rules that apply to 'me', one per line, into out (NUL terminated,
 * cut short if they do not fit).  Returns the length.
 */
size_t sudoers_list(const struct passwd *me, char *out, size_t len);

/* Is the user in the group named?  (From /etc/group, read now.) */
bool in_group(const struct passwd *pw, const char *group);

#endif
