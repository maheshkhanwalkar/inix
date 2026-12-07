/* wc: count lines, words and bytes. */
#include <ctype.h>
#include <stdio.h>

static unsigned long tl, tw, tb;

static void count(FILE *f, const char *name)
{
	unsigned long l = 0, w = 0, b = 0;
	int c, inword = 0;

	while ((c = getc(f)) != EOF) {
		b++;
		if (c == '\n')
			l++;
		if (isspace(c))
			inword = 0;
		else if (!inword) {
			inword = 1;
			w++;
		}
	}
	printf("%7lu %7lu %7lu %s\n", l, w, b, name);
	tl += l, tw += w, tb += b;
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		count(stdin, "");
		return 0;
	}
	for (int i = 1; i < argc; i++) {
		FILE *f = fopen(argv[i], "r");
		if (!f) {
			perror(argv[i]);
			continue;
		}
		count(f, argv[i]);
		fclose(f);
	}
	if (argc > 2)
		printf("%7lu %7lu %7lu total\n", tl, tw, tb);
	return 0;
}
