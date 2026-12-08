/*
 * chown: change file owners and groups.
 *   chown user file...  chown user:group file...  chown :group file...
 * Users and groups are names or numbers.
 */
#include <errno.h>
#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* A name from the database or a number; false if it is neither. */
static bool lookup(const char *s, bool group, unsigned *id)
{
	char *end;
	if (group) {
		struct group *gr = getgrnam(s);
		if (gr) {
			*id = gr->gr_gid;
			return true;
		}
	} else {
		struct passwd *pw = getpwnam(s);
		if (pw) {
			*id = pw->pw_uid;
			return true;
		}
	}
	*id = strtoul(s, &end, 10);
	return *s && *end == '\0';
}

int main(int argc, char **argv)
{
	unsigned uid = -1, gid = -1;
	int status = 0;

	if (argc < 3) {
		fprintf(stderr, "usage: chown [user][:group] file...\n");
		return 2;
	}
	char *colon = strchr(argv[1], ':');
	if (colon)
		*colon++ = '\0';
	if ((*argv[1] && !lookup(argv[1], false, &uid)) || (colon && !lookup(colon, true, &gid))) {
		fprintf(stderr, "chown: unknown user or group\n");
		return 1;
	}
	for (int i = 2; i < argc; i++) {
		if (chown(argv[i], uid, gid) < 0) {
			fprintf(stderr, "chown: %s: %s\n", argv[i], strerror(errno));
			status = 1;
		}
	}
	return status;
}
