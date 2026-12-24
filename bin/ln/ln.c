/*
 * ln: make links.
 *
 *   ln [-sf] target name
 *   ln [-sf] target... dir
 *
 * A hard link by default (another name for the same file, in the same
 * file system); -s makes symbolic links, whose target is kept as given:
 * a relative one is from the link's directory.  -f replaces what is
 * there already.
 */
#include <err.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

int main(int argc, char **argv)
{
	bool sym = false, force = false;
	int i = 1;
	struct stat st;

	for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
		for (char *o = argv[i] + 1; *o; o++) {
			if (*o == 's')
				sym = true;
			else if (*o == 'f')
				force = true;
			else
				goto usage;
		}
	}
	if (argc - i < 2)
		goto usage;
	const char *dst = argv[argc - 1];
	bool to_dir = stat(dst, &st) == 0 && S_ISDIR(st.st_mode);
	if (!to_dir && argc - i > 2)
		goto usage;

	int status = 0;
	for (; i < argc - 1; i++) {
		char path[PATH_MAX];
		if (to_dir) {
			const char *base = strrchr(argv[i], '/');
			snprintf(path, sizeof(path), "%s/%s", dst, base ? base + 1 : argv[i]);
		} else {
			snprintf(path, sizeof(path), "%s", dst);
		}
		if (force && lstat(path, &st) == 0 && !S_ISDIR(st.st_mode))
			unlink(path);
		if ((sym ? symlink(argv[i], path) : link(argv[i], path)) < 0) {
			warn("%s", path);
			status = 1;
		}
	}
	return status;
usage:
	fprintf(stderr, "usage: ln [-sf] target name | ln [-sf] target... dir\n");
	return 2;
}
