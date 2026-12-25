/* realpath: print each file's whole path, with . .. and links resolved. */
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	int c, quiet = 0, status = 0;

	while ((c = getopt(argc, argv, "q")) != -1) {
		if (c != 'q') {
			fprintf(stderr, "usage: realpath [-q] file ...\n");
			return 2;
		}
		quiet = 1;
	}
	if (optind == argc) {
		fprintf(stderr, "usage: realpath [-q] file ...\n");
		return 2;
	}
	for (int i = optind; i < argc; i++) {
		char buf[PATH_MAX];
		if (!realpath(argv[i], buf)) {
			if (!quiet)
				perror(argv[i]);
			status = 1;
			continue;
		}
		puts(buf);
	}
	return status;
}
