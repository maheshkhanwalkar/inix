/*
 * passwd: change a password.
 *   passwd [user]    (only root may name another user)
 */
#include <errno.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <inix/auth.h>

int main(int argc, char **argv)
{
	char old[128] = "", new[128];
	const char *user;
	struct passwd *pw;

	if (argc > 2) {
		fprintf(stderr, "usage: passwd [user]\n");
		return 2;
	}
	if (argc == 2) {
		user = argv[1];
	} else if ((pw = getpwuid(getuid()))) {
		user = pw->pw_name;
	} else {
		fprintf(stderr, "passwd: who are you?\n");
		return 1;
	}
	printf("Changing the password of %s.\n", user);

	char *p;
	if (getuid() != 0) {
		if (!(p = getpass("Old password:")))
			return 1;
		strlcpy(old, p, sizeof(old));
	}
	if (!(p = getpass("New password:")))
		return 1;
	strlcpy(new, p, sizeof(new));
	if (!(p = getpass("Retype new password:")))
		return 1;
	int r;
	if (strcmp(p, new) != 0) {
		fprintf(stderr, "passwd: the passwords differ\n");
		r = 1;
	} else if (!*new) {
		fprintf(stderr, "passwd: the password is empty\n");
		r = 1;
	} else if (auth_passwd(user, getuid() == 0 ? NULL : old, new) < 0) {
		fprintf(stderr, "passwd: %s\n",
			errno == EACCES ? "permission denied (wrong password?)" : strerror(errno));
		r = 1;
	} else {
		printf("Password changed.\n");
		r = 0;
	}
	explicit_bzero(old, sizeof(old));
	explicit_bzero(new, sizeof(new));
	explicit_bzero(p, strlen(p));
	return r;
}
