/*
 * cut: print parts of lines.
 *
 *   cut -b list [file ...]
 *   cut -c list [file ...]
 *   cut -f list [-d delim] [-s] [file ...]
 *
 * A list is numbers and ranges (N, N-M, N-, -M), from 1, separated by
 * commas.  -b counts bytes, -c characters (UTF-8), -f fields separated
 * by delim (a tab if not given); a line without it is printed whole,
 * unless -s.
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MAX_RANGES 64

static struct { long from, to; } ranges[MAX_RANGES];
static int nranges;

static bool selected(long n)
{
	for (int i = 0; i < nranges; i++)
		if (n >= ranges[i].from && n <= ranges[i].to)
			return true;
	return false;
}

static bool parse_list(char *s)
{
	for (char *item = strtok(s, ","); item; item = strtok(NULL, ",")) {
		if (nranges == MAX_RANGES)
			return false;
		char *dash = strchr(item, '-'), *end;
		long from = 1, to = 1L << 62;
		if (!dash) {
			from = to = strtol(item, &end, 10);
			if (*end)
				return false;
		} else {
			if (dash > item) {
				from = strtol(item, &end, 10);
				if (end != dash)
					return false;
			}
			if (dash[1]) {
				to = strtol(dash + 1, &end, 10);
				if (*end)
					return false;
			}
		}
		if (from < 1 || to < from)
			return false;
		ranges[nranges].from = from;
		ranges[nranges++].to = to;
	}
	return nranges > 0;
}

static void cut_line(const char *s, size_t len, int mode, char delim, bool only_delimited)
{
	if (mode == 'b' || mode == 'c') {
		long n = 0;
		for (size_t i = 0; i < len; i++) {
			bool cont = mode == 'c' && (s[i] & 0xc0) == 0x80;
			if (!cont)
				n++;
			if (selected(n))
				putchar(s[i]);
		}
		putchar('\n');
		return;
	}
	if (!memchr(s, delim, len)) {
		if (!only_delimited) {
			fwrite(s, 1, len, stdout);
			putchar('\n');
		}
		return;
	}
	long field = 1;
	bool first = true;
	size_t start = 0;
	for (size_t i = 0; i <= len; i++) {
		if (i < len && s[i] != delim)
			continue;
		if (selected(field)) {
			if (!first)
				putchar(delim);
			fwrite(s + start, 1, i - start, stdout);
			first = false;
		}
		field++;
		start = i + 1;
	}
	putchar('\n');
}

int main(int argc, char **argv)
{
	int c, mode = 0, status = 0;
	char delim = '\t';
	bool only_delimited = false;
	char *list = NULL;

	while ((c = getopt(argc, argv, "b:c:f:d:sn")) != -1) {
		switch (c) {
		case 'b':
		case 'c':
		case 'f':
			mode = c;
			list = optarg;
			break;
		case 'd':
			if (strlen(optarg) != 1) {
				fprintf(stderr, "cut: the delimiter is one character\n");
				return 2;
			}
			delim = optarg[0];
			break;
		case 's':
			only_delimited = true;
			break;
		case 'n':
			break;                  /* (POSIX's: do not split characters; we never do) */
		default:
			goto usage;
		}
	}
	if (!mode)
		goto usage;
	if (!parse_list(list)) {
		fprintf(stderr, "cut: bad list: %s\n", list);
		return 2;
	}
	int i = optind;
	do {
		FILE *f = stdin;
		if (i < argc && strcmp(argv[i], "-") != 0 && !(f = fopen(argv[i], "r"))) {
			perror(argv[i]);
			status = 1;
			continue;
		}
		char *line = NULL;
		size_t cap = 0;
		ssize_t n;
		while ((n = getline(&line, &cap, f)) > 0) {
			if (line[n - 1] == '\n')
				n--;
			cut_line(line, n, mode, delim, only_delimited);
		}
		free(line);
		if (f != stdin)
			fclose(f);
	} while (++i < argc);
	return status;
usage:
	fprintf(stderr, "usage: cut -b list | -c list | -f list [-d delim] [-s] [file ...]\n");
	return 2;
}
