/* cp: copy files.  cp src dst, or cp src... dir. */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

static int copy(const char *src, const char *dst)
{
	static char buf[65536];
	int in = open(src, O_RDONLY), out = -1, status = 1;
	ssize_t n;

	if (in < 0) {
		fprintf(stderr, "cp: %s: %s\n", src, strerror(errno));
		return 1;
	}
	if ((out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644)) < 0) {
		fprintf(stderr, "cp: %s: %s\n", dst, strerror(errno));
		goto out;
	}
	while ((n = read(in, buf, sizeof(buf))) > 0) {
		if (write(out, buf, n) != n) {
			fprintf(stderr, "cp: %s: %s\n", dst, strerror(errno));
			goto out;
		}
	}
	if (n < 0) {
		fprintf(stderr, "cp: %s: %s\n", src, strerror(errno));
		goto out;
	}
	status = 0;
out:
	close(in);
	if (out >= 0)
		close(out);
	return status;
}

int main(int argc, char **argv)
{
	struct stat st;
	if (argc < 3) {
		fprintf(stderr, "usage: cp src dst | cp src... dir\n");
		return 2;
	}
	const char *dst = argv[argc - 1];
	bool to_dir = stat(dst, &st) == 0 && S_ISDIR(st.st_mode);
	if (argc > 3 && !to_dir) {
		fprintf(stderr, "cp: %s: not a directory\n", dst);
		return 1;
	}
	int status = 0;
	for (int i = 1; i < argc - 1; i++) {
		char path[PATH_MAX];
		if (to_dir) {
			const char *base = strrchr(argv[i], '/');
			snprintf(path, sizeof(path), "%s/%s", dst, base ? base + 1 : argv[i]);
		} else {
			snprintf(path, sizeof(path), "%s", dst);
		}
		status |= copy(argv[i], path);
	}
	return status;
}
