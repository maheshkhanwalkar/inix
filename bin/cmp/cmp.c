/*
 * cmp: compare two files byte by byte.  Exits 0 if they are the same,
 * 1 if not, 2 on trouble.  -s: say nothing; -l: list every byte that
 * differs (its offset, from 1, and the two bytes in octal).
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static FILE *open_file(const char *path)
{
	if (strcmp(path, "-") == 0)
		return stdin;
	FILE *f = fopen(path, "r");
	if (!f)
		perror(path);
	return f;
}

int main(int argc, char **argv)
{
	int c, silent = 0, list = 0;

	while ((c = getopt(argc, argv, "sl")) != -1) {
		switch (c) {
		case 's': silent = 1; break;
		case 'l': list = 1; break;
		default:
			fprintf(stderr, "usage: cmp [-l | -s] file1 file2\n");
			return 2;
		}
	}
	if (argc - optind != 2) {
		fprintf(stderr, "usage: cmp [-l | -s] file1 file2\n");
		return 2;
	}
	const char *na = argv[optind], *nb = argv[optind + 1];
	FILE *a = open_file(na), *b = open_file(nb);
	if (!a || !b)
		return 2;

	long long offset = 1, line = 1;
	int differ = 0;
	for (;; offset++) {
		int ca = getc(a), cb = getc(b);
		if (ca == EOF || cb == EOF) {
			if (ca == cb)
				break;
			if (!silent)
				fprintf(stderr, "cmp: EOF on %s\n", ca == EOF ? na : nb);
			return 1;
		}
		if (ca != cb) {
			differ = 1;
			if (silent)
				return 1;
			if (!list) {
				printf("%s %s differ: char %lld, line %lld\n", na, nb, offset, line);
				return 1;
			}
			printf("%lld %o %o\n", offset, ca, cb);
		}
		if (ca == '\n')
			line++;
	}
	return differ;
}
