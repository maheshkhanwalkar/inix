/*
 * mktemp: make a file (or with -d a directory) of a new name, and print
 * it.  The template's trailing X's are replaced; without one it is
 * $TMPDIR/tmp.XXXXXXXXXX (TMPDIR: /tmp if unset).  -t: the template is
 * a name in $TMPDIR.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

/* splitmix64: well mixed, from any seed. */
static uint64_t next_random(uint64_t *state)
{
	uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
	return z ^ (z >> 31);
}

int main(int argc, char **argv)
{
	int c, dir = 0, quiet = 0, in_tmp = 0;

	while ((c = getopt(argc, argv, "dqt")) != -1) {
		switch (c) {
		case 'd': dir = 1; break;
		case 'q': quiet = 1; break;
		case 't': in_tmp = 1; break;
		default:
			fprintf(stderr, "usage: mktemp [-dqt] [template]\n");
			return 2;
		}
	}
	if (argc - optind > 1) {
		fprintf(stderr, "usage: mktemp [-dqt] [template]\n");
		return 2;
	}
	const char *tmp = getenv("TMPDIR");
	if (!tmp || !*tmp)
		tmp = "/tmp";
	char path[4096];
	int n;
	if (optind == argc)
		n = snprintf(path, sizeof(path), "%s/tmp.XXXXXXXXXX", tmp);
	else if (in_tmp)
		n = snprintf(path, sizeof(path), "%s/%s", tmp, argv[optind]);
	else
		n = snprintf(path, sizeof(path), "%s", argv[optind]);
	if (n < 0 || (size_t)n >= sizeof(path)) {
		fprintf(stderr, "mktemp: the name is too long\n");
		return 1;
	}
	size_t len = strlen(path), xs = 0;
	while (xs < len && path[len - 1 - xs] == 'X')
		xs++;
	if (xs < 3) {
		fprintf(stderr, "mktemp: too few X's in %s\n", path);
		return 1;
	}
	/*
	 * Each trailing X becomes a letter or digit, until a name is new.
	 * (mkstemp would take exactly six.)
	 */
	static const char chars[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	uint64_t seed = (uint64_t)ts.tv_nsec ^ ((uint64_t)ts.tv_sec << 20) ^ ((uint64_t)getpid() << 40);
	for (int tries = 0; tries < 1000; tries++) {
		for (size_t i = len - xs; i < len; i++)
			path[i] = chars[next_random(&seed) % (sizeof(chars) - 1)];
		int r = dir ? mkdir(path, 0700) : open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
		if (r >= 0) {
			if (!dir)
				close(r);
			puts(path);
			return 0;
		}
		if (errno != EEXIST)
			break;
	}
	if (!quiet)
		fprintf(stderr, "mktemp: %s: %s\n", path, strerror(errno));
	return 1;
}
