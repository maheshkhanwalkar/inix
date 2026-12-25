/*
 * chgrp: change the group of files.
 *
 *   chgrp [-hR] group file ...
 *
 * The group is a name or a number.  The owner may give a file to a
 * group they are in; root to any.  -R: directories and all below them
 * (symbolic links are not followed); -h: a symbolic link itself.
 */
#define _XOPEN_SOURCE 700
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <grp.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static gid_t gid;
static bool no_follow;
static int status;

static int change(const char *path, const struct stat *st, int type, struct FTW *ftw)
{
	(void)st;
	(void)ftw;
	bool link = type == FTW_SL || type == FTW_SLN;
	if (type == FTW_DNR || type == FTW_NS) {
		warn("%s", path);
		status = 1;
		return 0;
	}
	if (fchownat(AT_FDCWD, path, -1, gid, link || no_follow ? AT_SYMLINK_NOFOLLOW : 0) < 0) {
		warn("%s", path);
		status = 1;
	}
	return 0;
}

int main(int argc, char **argv)
{
	bool recursive = false;
	int c;
	while ((c = getopt(argc, argv, "hR")) != -1) {
		switch (c) {
		case 'h': no_follow = true; break;
		case 'R': recursive = true; break;
		default:
			fprintf(stderr, "usage: chgrp [-hR] group file ...\n");
			return 2;
		}
	}
	if (argc - optind < 2) {
		fprintf(stderr, "usage: chgrp [-hR] group file ...\n");
		return 2;
	}
	const char *name = argv[optind];
	struct group *gr = getgrnam(name);
	char *end;
	if (gr) {
		gid = gr->gr_gid;
	} else {
		gid = strtoul(name, &end, 10);
		if (!*name || *end)
			errx(1, "%s: no such group", name);
	}
	for (int i = optind + 1; i < argc; i++) {
		if (recursive) {
			if (nftw(argv[i], change, 16, FTW_PHYS) < 0) {
				warn("%s", argv[i]);
				status = 1;
			}
		} else if (fchownat(AT_FDCWD, argv[i], -1, gid, no_follow ? AT_SYMLINK_NOFOLLOW : 0) < 0) {
			warn("%s", argv[i]);
			status = 1;
		}
	}
	return status;
}
