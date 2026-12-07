/* sync: have a file system's disk write its cache (sync file...; default "."). */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	int status = 0;
	for (int i = argc > 1 ? 1 : 0; i < argc; i++) {
		const char *path = i ? argv[i] : ".";
		int fd = open(path, O_RDONLY);
		if (fd < 0 || fsync(fd) < 0) {
			fprintf(stderr, "sync: %s: %s\n", path, strerror(errno));
			status = 1;
		}
		if (fd >= 0)
			close(fd);
	}
	return status;
}
