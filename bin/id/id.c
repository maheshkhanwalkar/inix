/*
 * id: print the user and group ids of this process, or of a user, with
 * their names.
 *
 *   id [user]
 *   id -G [-n] [user]
 *   id -g [-n] [user]
 *   id -u [-n] [user]
 *
 * As POSIX has it: -u the user id alone, -g the group id, -G all the
 * groups; -n their names in place of the numbers.
 */
#include <err.h>
#include <grp.h>
#include <pwd.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <inix/sys/ucred.h>

static bool names;

static void print_user(uid_t uid)
{
	struct passwd *pw = getpwuid(uid);

	if (names && pw)
		printf("%s", pw->pw_name);
	else
		printf("%u", uid);
}

static void print_group(gid_t gid)
{
	struct group *gr = getgrgid(gid);

	if (names && gr)
		printf("%s", gr->gr_name);
	else
		printf("%u", gid);
}

/* Both, as id with no options prints them: 0(root). */
static void group_both(gid_t gid)
{
	struct group *gr = getgrgid(gid);
	printf(gr ? "%u(%s)" : "%u", gid, gr ? gr->gr_name : "");
}

static void usage(void)
{
	fprintf(stderr, "usage: id [-G | -g | -u] [-n] [user]\n");
	exit(2);
}

int main(int argc, char **argv)
{
	gid_t groups[NGROUPS_MAX + 1];
	int n, c, which = 0;
	uid_t uid;
	gid_t gid;

	while ((c = getopt(argc, argv, "Ggnu")) != -1) {
		switch (c) {
		case 'G':
		case 'g':
		case 'u':
			if (which && which != c)
				usage();
			which = c;
			break;
		case 'n':
			names = true;
			break;
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;
	if (argc > 1 || (names && !which))
		usage();

	if (argc == 1) {
		/* A user's, from the account files: its groups as login sets them. */
		struct passwd *pw = getpwnam(argv[0]);
		if (!pw) {
			char *end;
			unsigned long u = strtoul(argv[0], &end, 10);
			if (*argv[0] && !*end)
				pw = getpwuid(u);
		}
		if (!pw)
			errx(1, "%s: no such user", argv[0]);
		uid = pw->pw_uid;
		gid = pw->pw_gid;
		n = NGROUPS_MAX + 1;
		if (getgrouplist(pw->pw_name, gid, groups, &n) < 0)
			n = NGROUPS_MAX + 1;
		/* (The first is the login group itself: listed already.) */
		for (int i = 1; i < n; i++)
			groups[i - 1] = groups[i];
		n--;
	} else {
		uid = getuid();
		gid = getgid();
		n = getgroups(NGROUPS_MAX, groups);
		if (n < 0)
			n = 0;
	}

	switch (which) {
	case 'u':
		print_user(uid);
		break;
	case 'g':
		print_group(gid);
		break;
	case 'G':
		print_group(gid);
		for (int i = 0; i < n; i++) {
			if (groups[i] == gid)
				continue;
			putchar(' ');
			print_group(groups[i]);
		}
		break;
	default: {
		struct passwd *pw = getpwuid(uid);
		printf(pw ? "uid=%u(%s) gid=" : "uid=%u gid=", uid, pw ? pw->pw_name : "");
		group_both(gid);
		printf(" groups=");
		group_both(gid);
		for (int i = 0; i < n; i++) {
			if (groups[i] == gid)
				continue;
			putchar(',');
			group_both(groups[i]);
		}
	}
	}
	putchar('\n');
	return 0;
}
