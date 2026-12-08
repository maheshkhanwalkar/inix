#ifndef _SHADOW_H_
#define _SHADOW_H_

/*
 * An entry of /etc/shadow (readable by root only): name:hash:...
 * (the ageing fields that may follow are kept but not interpreted).
 */
struct spwd {
	char *sp_namp;
	char *sp_pwdp;                  /* see <inix/passwd.h> */
};

struct spwd *getspnam(const char *name);

#endif
