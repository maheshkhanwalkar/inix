/*
 * chown: change file owners and groups.
 *   chown [-h] user file...  chown [-h] user:group file...
 *   chown [-h] :group file...
 * Users and groups are names or numbers; -h changes a symbolic link
 * itself, not the file it leads to.
 */
#include <err.h>
#include <grp.h>
#include <pwd.h>
#include <stdbool.h>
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
	int status = 0, c;
	bool link = false;

	while ((c = getopt(argc, argv, "h")) != -1) {
		if (c != 'h')
			goto usage;
		link = true;
	}
	argc -= optind - 1;
	argv += optind - 1;
	if (argc < 3) {
usage:
		fprintf(stderr, "usage: chown [-h] [user][:group] file...\n");
		return 2;
	}
	char *colon = strchr(argv[1], ':');
	if (colon)
		*colon++ = '\0';
	if ((*argv[1] && !lookup(argv[1], false, &uid)) || (colon && !lookup(colon, true, &gid)))
		errx(1, "unknown user or group");
	for (int i = 2; i < argc; i++) {
		if ((link ? lchown : chown)(argv[i], uid, gid) < 0) {
			warn("%s", argv[i]);
			status = 1;
		}
	}
	return status;
}
