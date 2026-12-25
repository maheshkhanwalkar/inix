/*
 * userdel: remove a user account (root only).
 *
 *   userdel [-r] name
 *
 * The user goes from /etc/passwd and /etc/shadow, and from the member
 * lists in /etc/group.  Their own group (the one with their name, as
 * adduser makes) goes too, unless another user has it as theirs.  -r
 * removes their home directory and everything in it.  Root cannot be
 * removed.
 */
#define _XOPEN_SOURCE 700
#include <err.h>
#include <errno.h>
#include <ftw.h>
#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "../accounts/db.h"

static const char *name;
static gid_t own_gid = (gid_t)-1;       /* their group, to drop */

static bool drop_user(struct db_line *l, void *arg)
{
	(void)arg;
	return strcmp(l->field[0], name) != 0;
}

static bool edit_group(struct db_line *l, void *arg)
{
	(void)arg;
	if (l->nfields >= 3 && (gid_t)strtoul(l->field[2], NULL, 10) == own_gid &&
	    !strcmp(l->field[0], name))
		return false;
	if (l->nfields >= 4 && db_in_list(l->field[3], name)) {
		char list[DB_LINE];
		db_list_remove(l->field[3], name, list, sizeof(list));
		db_set(l, 3, list);
	}
	return true;
}

static int remove_one(const char *path, const struct stat *st, int type, struct FTW *ftw)
{
	(void)st;
	(void)ftw;
	if ((type == FTW_DP ? rmdir(path) : unlink(path)) < 0)
		warn("%s", path);
	return 0;
}

int main(int argc, char **argv)
{
	bool remove_home = false;
	int c;
	while ((c = getopt(argc, argv, "r")) != -1) {
		if (c != 'r') {
			fprintf(stderr, "usage: userdel [-r] name\n");
			return 2;
		}
		remove_home = true;
	}
	if (optind != argc - 1) {
		fprintf(stderr, "usage: userdel [-r] name\n");
		return 2;
	}
	name = argv[optind];
	if (getuid() != 0)
		errx(1, "only root may remove users");
	struct passwd *pw = getpwnam(name);
	if (!pw)
		errx(1, "%s: no such user", name);
	if (pw->pw_uid == 0)
		errx(1, "%s: root's account stays", name);
	char *home = strdup(pw->pw_dir);
	uid_t uid = pw->pw_uid;

	/* Their own group, if no one else has it as theirs. */
	struct group *gr = getgrgid(pw->pw_gid);
	if (gr && !strcmp(gr->gr_name, name)) {
		own_gid = gr->gr_gid;
		setpwent();
		struct passwd *other;
		while ((other = getpwent()))
			if (other->pw_gid == own_gid && strcmp(other->pw_name, name))
				own_gid = (gid_t)-1;
		endpwent();
	}

	if (db_rewrite("/etc/passwd", drop_user, NULL, NULL) < 0)
		err(1, "/etc/passwd");
	if (db_rewrite("/etc/shadow", drop_user, NULL, NULL) < 0)
		warn("/etc/shadow");
	if (db_rewrite("/etc/group", edit_group, NULL, NULL) < 0)
		warn("/etc/group");
	if (remove_home) {
		struct stat st;
		if (strcmp(home, "/") == 0 || stat(home, &st) < 0 || st.st_uid != uid)
			warnx("%s: not removed (not %s's own)", home, name);
		else
			nftw(home, remove_one, 16, FTW_DEPTH | FTW_PHYS);
	}
	return 0;
}
