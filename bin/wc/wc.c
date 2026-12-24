/* wc: count lines, words and bytes.  -l, -w, -c: only those. */
#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

static unsigned long tl, tw, tb;
static bool show_l = true, show_w = true, show_c = true;

static void report(unsigned long l, unsigned long w, unsigned long b, const char *name)
{
	if (show_l)
		printf("%7lu ", l);
	if (show_w)
		printf("%7lu ", w);
	if (show_c)
		printf("%7lu ", b);
	printf("%s\n", name);
}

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
	report(l, w, b, name);
	tl += l, tw += w, tb += b;
}

int main(int argc, char **argv)
{
	int first = 1;
	if (argc > 1 && argv[1][0] == '-' && argv[1][1]) {
		show_l = strchr(argv[1], 'l');
		show_w = strchr(argv[1], 'w');
		show_c = strchr(argv[1], 'c');
		first = 2;
	}
	if (first == argc) {
		count(stdin, "");
		return 0;
	}
	for (int i = first; i < argc; i++) {
		FILE *f = fopen(argv[i], "r");
		if (!f) {
			perror(argv[i]);
			continue;
		}
		count(f, argv[i]);
		fclose(f);
	}
	if (argc - first > 1)
		report(tl, tw, tb, "total");
	return 0;
}
