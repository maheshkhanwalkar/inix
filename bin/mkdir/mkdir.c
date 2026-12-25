/*
 * mkdir: make directories.
 *
 *   mkdir [-p] [-m mode] directory ...
 *
 * -p: the parents too, as needed, and no complaint if the directory is
 * there already.  -m: the mode (octal) instead of 777 less the umask.
 */
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

/*
 * After mkdir fails: is the directory there anyway?  (Not only EEXIST:
 * a mount point says EBUSY.)  errno stays mkdir's.
 */
static bool exists_as_dir(const char *path)
{
	struct stat st;
	int saved = errno;
	bool dir = stat(path, &st) == 0 && S_ISDIR(st.st_mode);
	errno = saved;
	return dir;
}

/* mkdir -p: each name along the path, from the top. */
static int make_parents(const char *path, mode_t mode)
{
	char buf[PATH_MAX];
	if (strlen(path) >= sizeof(buf)) {
		errno = ENAMETOOLONG;
		return -1;
	}
	strcpy(buf, path);
	for (char *s = buf + 1; *s; s++) {
		if (*s != '/')
			continue;
		*s = '\0';
		/* (The parents get the usual mode, writable by us, as POSIX says.) */
		if (mkdir(buf, 0777) < 0 && !exists_as_dir(buf))
			return -1;
		*s = '/';
	}
	if (mkdir(buf, mode) < 0 && !exists_as_dir(buf))
		return -1;
	return 0;
}

int main(int argc, char **argv)
{
	int c, status = 0;
	bool parents = false;
	mode_t mode = 0777;
	bool chmod_after = false;

	while ((c = getopt(argc, argv, "pm:")) != -1) {
		switch (c) {
		case 'p':
			parents = true;
			break;
		case 'm': {
			char *end;
			mode = strtol(optarg, &end, 8);
			if (*end || mode > 07777) {
				fprintf(stderr, "mkdir: bad mode: %s (octal, as 755)\n", optarg);
				return 2;
			}
			chmod_after = true;     /* (the umask does not apply to -m) */
			break;
		}
		default:
			goto usage;
		}
	}
	if (optind == argc)
		goto usage;
	for (int i = optind; i < argc; i++) {
		int r = parents ? make_parents(argv[i], mode) : mkdir(argv[i], mode);
		if (r < 0) {
			fprintf(stderr, "mkdir: %s: %s\n", argv[i], strerror(errno));
			status = 1;
			continue;
		}
		if (chmod_after && chmod(argv[i], mode) < 0) {
			fprintf(stderr, "mkdir: %s: %s\n", argv[i], strerror(errno));
			status = 1;
		}
	}
	return status;
usage:
	fprintf(stderr, "usage: mkdir [-p] [-m mode] directory ...\n");
	return 2;
}
