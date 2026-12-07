/* umount: detach a file system; it writes everything back and exits. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <inix/server.h>

int main(int argc, char **argv)
{
	int status = 0;
	if (argc < 2) {
		fprintf(stderr, "usage: umount dir ...\n");
		return 2;
	}
	for (int i = 1; i < argc; i++) {
		if (unmount(argv[i]) < 0) {
			fprintf(stderr, "umount: %s: %s\n", argv[i], strerror(errno));
			status = 1;
		}
	}
	return status;
}
