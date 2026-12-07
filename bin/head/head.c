/* head: print the first lines of files.  -n N (default 10). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void head(FILE *f, long n)
{
	int c;
	while (n > 0 && (c = getc(f)) != EOF) {
		putchar(c);
		if (c == '\n')
			n--;
	}
}

int main(int argc, char **argv)
{
	long n = 10;
	int i = 1, status = 0;

	if (argc > 2 && strcmp(argv[1], "-n") == 0) {
		n = atol(argv[2]);
		i = 3;
	}
	if (i == argc)
		head(stdin, n);
	for (; i < argc; i++) {
		FILE *f = fopen(argv[i], "r");
		if (!f) {
			perror(argv[i]);
			status = 1;
			continue;
		}
		head(f, n);
		fclose(f);
	}
	return status;
}
