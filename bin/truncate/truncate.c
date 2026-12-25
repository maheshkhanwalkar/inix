/*
 * truncate: set the size of files.
 *
 *   truncate [-c] -s [+|-]size[K|M|G] file ...
 *
 * +size and -size grow or shrink the file by that much.  A file that
 * is not there is made (empty, then the size), unless -c.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

/* "10", "4K", "1M", "2G" (powers of 1024); -1 if not a size. */
static long long parse_size(const char *s)
{
	char *end;
	long long v = strtoll(s, &end, 10);
	if (end == s || v < 0)
		return -1;
	switch (*end) {
	case '\0': return v;
	case 'K': case 'k': v <<= 10; break;
	case 'M': case 'm': v <<= 20; break;
	case 'G': case 'g': v <<= 30; break;
	case 'T': case 't': v <<= 40; break;
	default: return -1;
	}
	return end[1] == '\0' || (end[1] == 'B' && !end[2]) ? v : -1;
}

int main(int argc, char **argv)
{
	int c, status = 0;
	bool no_create = false;
	const char *size_arg = NULL;

	while ((c = getopt(argc, argv, "cs:")) != -1) {
		switch (c) {
		case 'c': no_create = true; break;
		case 's': size_arg = optarg; break;
		default: goto usage;
		}
	}
	if (!size_arg || optind == argc)
		goto usage;
	int rel = size_arg[0] == '+' ? 1 : size_arg[0] == '-' ? -1 : 0;
	long long size = parse_size(size_arg + (rel != 0));
	if (size < 0) {
		fprintf(stderr, "truncate: bad size: %s\n", size_arg);
		return 2;
	}
	for (int i = optind; i < argc; i++) {
		int fd = open(argv[i], O_WRONLY | (no_create ? 0 : O_CREAT), 0666);
		if (fd < 0) {
			if (!(no_create && errno == ENOENT)) {
				fprintf(stderr, "truncate: %s: %s\n", argv[i], strerror(errno));
				status = 1;
			}
			continue;
		}
		long long to = size;
		if (rel) {
			struct stat st;
			if (fstat(fd, &st) < 0) {
				fprintf(stderr, "truncate: %s: %s\n", argv[i], strerror(errno));
				status = 1;
				close(fd);
				continue;
			}
			to = st.st_size + rel * size;
			if (to < 0)
				to = 0;
		}
		if (ftruncate(fd, to) < 0) {
			fprintf(stderr, "truncate: %s: %s\n", argv[i], strerror(errno));
			status = 1;
		}
		close(fd);
	}
	return status;
usage:
	fprintf(stderr, "usage: truncate [-c] -s [+|-]size[K|M|G] file ...\n");
	return 2;
}
