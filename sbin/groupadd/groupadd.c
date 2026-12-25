/*
 * groupadd: add a group (root only).
 *
 *   groupadd [-g gid] name
 *
 * The group gets the id given, or the lowest free one from 1000 up.
 * Users join it with usermod -aG.
 */
#include <err.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "../accounts/db.h"

static bool keep(struct db_line *l, void *arg)
{
	(void)l;
	(void)arg;
	return true;
}

int main(int argc, char **argv)
{
	long gid = -1;
	int c;
	while ((c = getopt(argc, argv, "g:")) != -1) {
		char *end;
		if (c != 'g' || (gid = strtol(optarg, &end, 10), *end) || gid < 0 || gid > 65535) {
			fprintf(stderr, "usage: groupadd [-g gid] name\n");
			return 2;
		}
	}
	if (optind != argc - 1) {
		fprintf(stderr, "usage: groupadd [-g gid] name\n");
		return 2;
	}
	const char *name = argv[optind];
	if (getuid() != 0)
		errx(1, "only root may add groups");
	if (!db_valid_name(name))
		errx(1, "names are a-z, 0-9, _ and -, starting with a letter");
	if (getgrnam(name))
		errx(1, "%s exists already", name);
	if (gid >= 0 && getgrgid(gid))
		errx(1, "group %ld exists already (%s)", gid, getgrgid(gid)->gr_name);
	if (gid < 0)
		for (gid = 1000; getgrgid(gid); gid++)
			;
	char line[128];
	snprintf(line, sizeof(line), "%s:x:%ld:\n", name, gid);
	if (db_rewrite("/etc/group", keep, NULL, line) < 0)
		err(1, "/etc/group");
	return 0;
}
