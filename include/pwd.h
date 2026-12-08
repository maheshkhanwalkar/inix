#ifndef _PWD_H_
#define _PWD_H_

#include <sys/types.h>

/* An entry of /etc/passwd: name:password:uid:gid:gecos:home:shell */
struct passwd {
	char *pw_name;
	char *pw_passwd;                /* "x": in /etc/shadow */
	uid_t pw_uid;
	gid_t pw_gid;
	char *pw_gecos;                 /* the full name */
	char *pw_dir;
	char *pw_shell;
};

/* These return static storage, overwritten by the next call. */
struct passwd *getpwnam(const char *name);
struct passwd *getpwuid(uid_t uid);
void setpwent(void);
struct passwd *getpwent(void);
void endpwent(void);

#endif
