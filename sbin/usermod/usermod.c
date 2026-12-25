/*
 * usermod: change a user account (root only).
 *
 *   usermod [-LU] [-c comment] [-d home [-m]] [-g group] [-G group,... [-a]]
 *           [-l new-name] [-s shell] name
 *
 * -g sets the user's own group, -G the others they are in (with -a,
 * added to those they are in already).  -l renames them, in the group
 * lists too.  -L locks the account (a ! before the password's hash, so
 * that no password matches) and -U unlocks it.  -m moves the home
 * directory's contents to the new one.
 */
#include <err.h>
#include <errno.h>
#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "../accounts/db.h"

static const char *name, *comment, *home, *shell, *groups, *new_name;
static long gid = -1;
static bool append, lock, unlock;

static bool edit_passwd(struct db_line *l, void *arg)
{
	(void)arg;
	if (strcmp(l->field[0], name) || l->nfields < 7)
		return true;
	char num[24];
	if (new_name)
		db_set(l, 0, new_name);
	if (gid >= 0) {
		snprintf(num, sizeof(num), "%ld", gid);
		db_set(l, 3, num);
	}
	if (comment)
		db_set(l, 4, comment);
	if (home)
		db_set(l, 5, home);
	if (shell)
		db_set(l, 6, shell);
	return true;
}

static bool edit_shadow(struct db_line *l, void *arg)
{
	(void)arg;
	if (strcmp(l->field[0], name))
		return true;
	if (new_name)
		db_set(l, 0, new_name);
	if (l->nfields >= 2) {
		const char *hash = l->field[1];
		char locked[DB_LINE];
		if (lock && hash[0] != '!') {
			snprintf(locked, sizeof(locked), "!%s", hash);
			db_set(l, 1, locked);
		} else if (unlock && hash[0] == '!') {
			if (!hash[1] || !strcmp(hash + 1, "*"))
				warnx("%s has no password to unlock: set one with passwd", name);
			else
				db_set(l, 1, hash + 1);
		}
	}
	return true;
}

static bool edit_group(struct db_line *l, void *arg)
{
	(void)arg;
	if (l->nfields < 4)
		return true;
	const char *members = l->field[3];
	char list[DB_LINE];
	bool member = db_in_list(members, name);
	bool want = member;
	if (groups) {
		bool named = db_in_list(groups, l->field[0]);
		want = named || (append && member);
	}
	if (member && (!want || new_name)) {
		db_list_remove(members, name, list, sizeof(list));
		db_set(l, 3, list);
		members = l->field[3];
		member = false;
	}
	if (want && !member) {
		const char *who = new_name ? new_name : name;
		snprintf(list, sizeof(list), "%s%s%s", members, members[0] ? "," : "", who);
		db_set(l, 3, list);
	}
	return true;
}

static void usage(void)
{
	fprintf(stderr, "usage: usermod [-LU] [-c comment] [-d home [-m]] [-g group] "
			"[-G group,... [-a]]\n               [-l new-name] [-s shell] name\n");
	exit(2);
}

int main(int argc, char **argv)
{
	bool move = false;
	int c;
	const char *group = NULL;
	while ((c = getopt(argc, argv, "LUac:d:g:G:l:ms:")) != -1) {
		switch (c) {
		case 'L': lock = true; break;
		case 'U': unlock = true; break;
		case 'a': append = true; break;
		case 'c': comment = optarg; break;
		case 'd': home = optarg; break;
		case 'g': group = optarg; break;
		case 'G': groups = optarg; break;
		case 'l': new_name = optarg; break;
		case 'm': move = true; break;
		case 's': shell = optarg; break;
		default: usage();
		}
	}
	if (optind != argc - 1 || (lock && unlock) || (append && !groups) || (move && !home))
		usage();
	name = argv[optind];
	if (getuid() != 0)
		errx(1, "only root may change accounts");
	struct passwd *pw = getpwnam(name);
	if (!pw)
		errx(1, "%s: no such user", name);
	char *old_home = strdup(pw->pw_dir);
	for (const char *s = comment ? comment : ""; *s; s++)
		if (*s == ':' || *s == '\n')
			errx(1, "the comment may not have ':' in it");
	if ((home && strchr(home, ':')) || (shell && strchr(shell, ':')))
		errx(1, "names may not have ':' in them");
	if (new_name && (!db_valid_name(new_name) || getpwnam(new_name)))
		errx(1, "%s: %s", new_name, getpwnam(new_name) ? "exists already" :
			"names are a-z, 0-9, _ and -, starting with a letter");
	if (group) {
		struct group *gr = getgrnam(group);
		char *end;
		long n = strtol(group, &end, 10);
		if (gr)
			gid = gr->gr_gid;
		else if (*end == '\0' && getgrgid(n))
			gid = n;
		else
			errx(1, "%s: no such group", group);
	}
	if (groups) {
		char *copy = strdup(groups);
		for (char *g = strtok(copy, ","); g; g = strtok(NULL, ","))
			if (!getgrnam(g))
				errx(1, "%s: no such group", g);
		free(copy);
	}

	if (db_rewrite("/etc/passwd", edit_passwd, NULL, NULL) < 0)
		err(1, "/etc/passwd");
	if ((new_name || lock || unlock) && db_rewrite("/etc/shadow", edit_shadow, NULL, NULL) < 0)
		warn("/etc/shadow");
	if ((new_name || groups) && db_rewrite("/etc/group", edit_group, NULL, NULL) < 0)
		warn("/etc/group");
	if (home && move && strcmp(home, old_home)) {
		if (rename(old_home, home) < 0)
			warn("moving %s to %s", old_home, home);
	} else if (home && access(home, F_OK) < 0) {
		warnx("%s does not exist", home);
	}
	return 0;
}
