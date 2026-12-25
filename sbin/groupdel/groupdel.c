/*
 * groupdel: remove a group (root only).
 *
 *   groupdel name
 *
 * Not a group that is some user's own (see usermod -g), nor wheel.
 */
#include <err.h>
#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "../accounts/db.h"

static const char *name;

static bool drop(struct db_line *l, void *arg)
{
	(void)arg;
	return strcmp(l->field[0], name) != 0;
}

int main(int argc, char **argv)
{
	if (argc != 2) {
		fprintf(stderr, "usage: groupdel name\n");
		return 2;
	}
	name = argv[1];
	if (getuid() != 0)
		errx(1, "only root may remove groups");
	struct group *gr = getgrnam(name);
	if (!gr)
		errx(1, "%s: no such group", name);
	if (gr->gr_gid == 0)
		errx(1, "%s: the administrators' group stays", name);
	gid_t gid = gr->gr_gid;
	struct passwd *pw;
	setpwent();
	while ((pw = getpwent()))
		if (pw->pw_gid == gid)
			errx(1, "%s is %s's own group (usermod -g first)", name, pw->pw_name);
	endpwent();
	if (db_rewrite("/etc/group", drop, NULL, NULL) < 0)
		err(1, "/etc/group");
	return 0;
}
