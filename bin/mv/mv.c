/* mv: rename files.  mv src dst, or mv src... dir (within one file system). */
#include <err.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

int main(int argc, char **argv)
{
	struct stat st;
	if (argc < 3) {
		fprintf(stderr, "usage: mv src dst | mv src... dir\n");
		return 2;
	}
	const char *dst = argv[argc - 1];
	bool to_dir = stat(dst, &st) == 0 && S_ISDIR(st.st_mode);
	int status = 0;
	for (int i = 1; i < argc - 1; i++) {
		char path[PATH_MAX];
		if (to_dir) {
			const char *base = strrchr(argv[i], '/');
			snprintf(path, sizeof(path), "%s/%s", dst, base ? base + 1 : argv[i]);
		} else {
			snprintf(path, sizeof(path), "%s", dst);
		}
		if (rename(argv[i], path) < 0) {
			warnx("%s: %s", argv[i],
				errno == EXDEV ? "cannot move across file systems" : strerror(errno));
			status = 1;
		}
	}
	return status;
}
