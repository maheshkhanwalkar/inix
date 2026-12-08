#ifndef _GRP_H_
#define _GRP_H_

#include <sys/types.h>

/* An entry of /etc/group: name:password:gid:member,member,... */
struct group {
	char *gr_name;
	char *gr_passwd;
	gid_t gr_gid;
	char **gr_mem;                  /* NULL terminated */
};

/* These return static storage, overwritten by the next call. */
struct group *getgrnam(const char *name);
struct group *getgrgid(gid_t gid);
void setgrent(void);
struct group *getgrent(void);
void endgrent(void);

/*
 * The groups of a user: 'group' (the primary one) and every group that
 * lists the user.  *ngroups is the room in groups on entry and the count
 * on return; returns -1 if they did not all fit.
 */
int getgrouplist(const char *user, gid_t group, gid_t *groups, int *ngroups);

#endif
