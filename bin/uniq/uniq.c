/*
 * uniq: print the lines of its input but the repeats of the line before.
 *
 *   uniq [-c] [-d | -u] [-i] [-f fields] [-s chars] [input [output]]
 *
 * -c: each line with how many times it came; -d: only lines repeated;
 * -u: only lines not; -i: case ignored; -f, -s: compare past the first
 * fields (blanks then non-blanks) and then chars characters.
 */
#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

static bool counts, dups, singles, fold;
static long skip_fields, skip_chars;

static const char *compared(const char *s)
{
	for (long f = 0; f < skip_fields; f++) {
		while (*s == ' ' || *s == '\t')
			s++;
		while (*s && *s != ' ' && *s != '\t' && *s != '\n')
			s++;
	}
	for (long c = 0; c < skip_chars && *s && *s != '\n'; c++)
		s++;
	return s;
}

static bool same(const char *a, const char *b)
{
	a = compared(a);
	b = compared(b);
	return fold ? strcasecmp(a, b) == 0 : strcmp(a, b) == 0;
}

static void show(const char *line, long n, FILE *out)
{
	if ((dups && n < 2) || (singles && n > 1))
		return;
	if (counts)
		fprintf(out, "%7ld %s", n, line);
	else
		fputs(line, out);
}

int main(int argc, char **argv)
{
	int c;

	while ((c = getopt(argc, argv, "cduif:s:")) != -1) {
		switch (c) {
		case 'c': counts = true; break;
		case 'd': dups = true; break;
		case 'u': singles = true; break;
		case 'i': fold = true; break;
		case 'f': skip_fields = atol(optarg); break;
		case 's': skip_chars = atol(optarg); break;
		default:
			fprintf(stderr, "usage: uniq [-c] [-d | -u] [-i] [-f fields] [-s chars] [input [output]]\n");
			return 2;
		}
	}
	FILE *in = stdin, *out = stdout;
	if (optind < argc && strcmp(argv[optind], "-") != 0 && !(in = fopen(argv[optind], "r"))) {
		perror(argv[optind]);
		return 2;
	}
	if (optind + 1 < argc && !(out = fopen(argv[optind + 1], "w"))) {
		perror(argv[optind + 1]);
		return 2;
	}
	char *prev = NULL, *line = NULL;
	size_t pcap = 0, lcap = 0;
	ssize_t n;
	long times = 0;
	while ((n = getline(&line, &lcap, in)) > 0) {
		if (line[n - 1] != '\n') {
			/* (A last line without a newline is shown with one.) */
			if ((size_t)n + 2 > lcap)
				line = realloc(line, lcap = n + 2);
			line[n] = '\n';
			line[n + 1] = '\0';
		}
		if (prev && same(prev, line)) {
			times++;
			continue;
		}
		if (prev)
			show(prev, times, out);
		/* (Swap the buffers: line becomes prev.) */
		char *t = prev;
		size_t tc = pcap;
		prev = line;
		pcap = lcap;
		line = t;
		lcap = tc;
		times = 1;
	}
	if (prev)
		show(prev, times, out);
	return fflush(out) == 0 ? 0 : 1;
}
