/*
 * readlink: print what a symbolic link points to.  -f: the file's whole
 * path, with every link followed (as realpath).  -n: no newline.
 */
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	int c, follow = 0, newline = 1, status = 0;

	while ((c = getopt(argc, argv, "fn")) != -1) {
		switch (c) {
		case 'f': follow = 1; break;
		case 'n': newline = 0; break;
		default:
			fprintf(stderr, "usage: readlink [-fn] file ...\n");
			return 2;
		}
	}
	if (optind == argc) {
		fprintf(stderr, "usage: readlink [-fn] file ...\n");
		return 2;
	}
	for (int i = optind; i < argc; i++) {
		char buf[PATH_MAX];
		if (follow) {
			if (!realpath(argv[i], buf)) {
				status = 1;
				continue;
			}
		} else {
			ssize_t n = readlink(argv[i], buf, sizeof(buf) - 1);
			if (n < 0) {
				status = 1;             /* (quietly, as others do) */
				continue;
			}
			buf[n] = '\0';
		}
		fputs(buf, stdout);
		if (newline)
			putchar('\n');
	}
	return status;
}
