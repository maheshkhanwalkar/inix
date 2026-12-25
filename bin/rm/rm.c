/*
 * rm: remove files.
 *
 *   rm [-frv] file ...
 *
 * -r: directories too, with everything in them (depth first; symbolic
 * links are removed, not followed).  -f: no message for files that are
 * not there, and the status is 0 for them.  -v: each name as it goes.
 */
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

static bool force, recursive, verbose;

static int complain(const char *path)
{
	if (force && errno == ENOENT)
		return 0;
	fprintf(stderr, "rm: %s: %s\n", path, strerror(errno));
	return 1;
}

static int removed(const char *path)
{
	if (verbose)
		printf("removed %s\n", path);
	return 0;
}

static int remove_path(const char *path)
{
	struct stat st;
	if (lstat(path, &st) < 0)
		return complain(path);
	if (!S_ISDIR(st.st_mode))
		return unlink(path) < 0 ? complain(path) : removed(path);
	if (!recursive) {
		fprintf(stderr, "rm: %s: is a directory (rm -r, or rmdir)\n", path);
		return 1;
	}
	DIR *d = opendir(path);
	if (!d)
		return complain(path);
	int status = 0;
	struct dirent *e;
	while ((e = readdir(d))) {
		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
			continue;
		char sub[PATH_MAX];
		if (snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name) >= (int)sizeof(sub)) {
			fprintf(stderr, "rm: %s/%s: name too long\n", path, e->d_name);
			status = 1;
			continue;
		}
		status |= remove_path(sub);
	}
	closedir(d);
	if (status)
		return status;                  /* (it is not empty) */
	return rmdir(path) < 0 ? complain(path) : removed(path);
}

int main(int argc, char **argv)
{
	int c, status = 0;

	while ((c = getopt(argc, argv, "frRv")) != -1) {
		switch (c) {
		case 'f': force = true; break;
		case 'r': case 'R': recursive = true; break;
		case 'v': verbose = true; break;
		default:
			fprintf(stderr, "usage: rm [-frv] file ...\n");
			return 2;
		}
	}
	if (optind == argc && !force) {
		fprintf(stderr, "usage: rm [-frv] file ...\n");
		return 2;
	}
	for (int i = optind; i < argc; i++) {
		/* (Not . or .., nor / itself: the trailing name decides.) */
		const char *base = strrchr(argv[i], '/');
		base = base ? base + 1 : argv[i];
		if (recursive && (!strcmp(base, ".") || !strcmp(base, "..") ||
				  strspn(argv[i], "/") == strlen(argv[i]))) {
			fprintf(stderr, "rm: %s: not removing that\n", argv[i]);
			status = 1;
			continue;
		}
		status |= remove_path(argv[i]);
	}
	return status;
}
