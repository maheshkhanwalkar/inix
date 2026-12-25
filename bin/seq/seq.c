/*
 * seq: print a sequence of numbers.
 *
 *   seq [-w] [-s sep] [first [step]] last
 *
 * Integers are printed as integers; with a fraction anywhere, numbers
 * get as many decimals as the most precise of first and step.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static double number(const char *s, int *decimals)
{
	char *end;
	double v = strtod(s, &end);
	if (end == s || *end) {
		fprintf(stderr, "seq: not a number: %s\n", s);
		exit(2);
	}
	const char *dot = strchr(s, '.');
	if (dot) {
		int d = strspn(dot + 1, "0123456789");
		if (d > *decimals)
			*decimals = d;
	}
	return v;
}

int main(int argc, char **argv)
{
	const char *sep = "\n";
	int c, decimals = 0, ignore = 0;
	int wide = 0;

	while ((c = getopt(argc, argv, "+ws:")) != -1) {
		switch (c) {
		case 'w': wide = 1; break;
		case 's': sep = optarg; break;
		default:
			fprintf(stderr, "usage: seq [-w] [-s sep] [first [step]] last\n");
			return 2;
		}
	}
	argc -= optind;
	argv += optind;
	if (argc < 1 || argc > 3) {
		fprintf(stderr, "usage: seq [-w] [-s sep] [first [step]] last\n");
		return 2;
	}
	double first = 1, step = 1, last;
	last = number(argv[argc - 1], &ignore);
	if (argc > 1)
		first = number(argv[0], &decimals);
	if (argc > 2)
		step = number(argv[1], &decimals);
	if (step == 0) {
		fprintf(stderr, "seq: the step is 0\n");
		return 2;
	}
	int width = 0;
	if (wide) {
		char a[64], b[64];
		int wa = snprintf(a, sizeof(a), "%.*f", decimals, first);
		int wb = snprintf(b, sizeof(b), "%.*f", decimals, last);
		width = wa > wb ? wa : wb;
	}
	/* (Counted, not summed, so that 0.1 steps do not drift.) */
	double n = floor((last - first) / step + 1e-9);
	for (long i = 0; i <= n; i++) {
		double v = first + i * step;
		printf("%s%0*.*f", i ? sep : "", width, decimals, v);
	}
	if (n >= 0)
		putchar('\n');
	return 0;
}
