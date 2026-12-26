/*
 * mv: rename files (within one file system).
 *
 *   mv [-f | -i | -n] src dst
 *   mv [-f | -i | -n] src... dir
 *
 * -i asks before replacing a file, -n replaces none, -f (the default)
 * replaces without asking; the last given counts, as POSIX has it.
 */
#include <err.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

static char mode = 'f';

static int usage(void)
{
	fprintf(stderr, "usage: mv [-f | -i | -n] src dst | mv [-f | -i | -n] src... dir\n");
	return 2;
}

/* Whether to put src at path, which may be there already. */
static bool may_replace(const char *path)
{
	struct stat st;
	char answer[16];

	if (mode == 'f' || lstat(path, &st) < 0)
		return true;
	if (mode == 'n')
		return false;
	fprintf(stderr, "overwrite %s? ", path);
	return fgets(answer, sizeof(answer), stdin) && (answer[0] == 'y' || answer[0] == 'Y');
}

int main(int argc, char **argv)
{
	struct stat st;
	int c;

	while ((c = getopt(argc, argv, "fin")) != -1) {
		if (c == '?')
			return usage();
		mode = c;
	}
	argc -= optind;
	argv += optind;
	if (argc < 2)
		return usage();
	const char *dst = argv[argc - 1];
	bool to_dir = stat(dst, &st) == 0 && S_ISDIR(st.st_mode);
	if (argc > 2 && !to_dir)
		errx(1, "%s: not a directory", dst);
	int status = 0;
	for (int i = 0; i < argc - 1; i++) {
		char path[PATH_MAX];
		if (to_dir) {
			const char *base = strrchr(argv[i], '/');
			snprintf(path, sizeof(path), "%s/%s", dst, base ? base + 1 : argv[i]);
		} else {
			snprintf(path, sizeof(path), "%s", dst);
		}
		if (!may_replace(path))
			continue;
		if (rename(argv[i], path) < 0) {
			warnx("%s: %s", argv[i],
			      errno == EXDEV ? "cannot move across file systems" : strerror(errno));
			status = 1;
		}
	}
	return status;
}
