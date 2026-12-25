/*
 * groups: the groups a user is in.
 *
 *   groups [user ...]
 *
 * Without a user, ours (those of this process); with users, each one's
 * own group and the groups that list them, from /etc/group.
 */
#include <err.h>
#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void print_gid(gid_t gid, int *n)
{
	struct group *gr = getgrgid(gid);
	if (gr)
		printf("%s%s", (*n)++ ? " " : "", gr->gr_name);
	else
		printf("%s%u", (*n)++ ? " " : "", (unsigned)gid);
}

int main(int argc, char **argv)
{
	int status = 0;
	if (argc == 1) {
		gid_t list[64];
		int n = getgroups(64, list), printed = 0;
		gid_t gid = getgid();
		print_gid(gid, &printed);
		for (int i = 0; i < n; i++)
			if (list[i] != gid)
				print_gid(list[i], &printed);
		putchar('\n');
		return 0;
	}
	for (int i = 1; i < argc; i++) {
		struct passwd *pw = getpwnam(argv[i]);
		if (!pw) {
			warnx("%s: no such user", argv[i]);
			status = 1;
			continue;
		}
		int printed = 0;
		gid_t own = pw->pw_gid;
		if (argc > 2)
			printf("%s : ", argv[i]);
		print_gid(own, &printed);
		struct group *gr;
		setgrent();
		while ((gr = getgrent())) {
			if (gr->gr_gid == own)
				continue;
			for (char **m = gr->gr_mem; *m; m++)
				if (!strcmp(*m, argv[i])) {
					printf(" %s", gr->gr_name);
					break;
				}
		}
		endgrent();
		putchar('\n');
	}
	return status;
}
