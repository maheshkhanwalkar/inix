/*
 * getopt: options in the POSIX way.  "ab:c" takes -a, -b with an
 * argument (-bfoo or -b foo) and -c; options may be grouped (-ac), and
 * "--" or the first argument that is not an option ends them.  A ':'
 * first in optstring makes it quiet, and a missing argument gives ':'.
 */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

char *optarg;
int optind = 1, opterr = 1, optopt;

int getopt(int argc, char *const argv[], const char *optstring)
{
	static int pos = 1;             /* the next option letter in argv[optind] */
	bool quiet = optstring[0] == ':';

	if (optind == 0) {              /* (a request to start over) */
		optind = 1;
		pos = 1;
	}
	if (pos == 1) {
		if (optind >= argc || argv[optind][0] != '-' || argv[optind][1] == '\0')
			return -1;
		if (strcmp(argv[optind], "--") == 0) {
			optind++;
			return -1;
		}
	}
	const char *arg = argv[optind];
	int c = optopt = arg[pos++];
	const char *spec = c == ':' ? NULL : strchr(optstring + quiet, c);
	const char *rest = arg + pos;   /* what follows the letter */

	if (*rest == '\0' || (spec && spec[1] == ':')) {
		optind++;               /* done with this argument */
		pos = 1;
	}
	if (!spec) {
		if (opterr && !quiet)
			fprintf(stderr, "%s: unknown option -- %c\n", argv[0], c);
		return '?';
	}
	if (spec[1] != ':')
		return c;
	if (*rest) {
		optarg = (char *)rest;  /* -bfoo */
		return c;
	}
	if (optind >= argc) {
		if (opterr && !quiet)
			fprintf(stderr, "%s: option requires an argument -- %c\n", argv[0], c);
		return quiet ? ':' : '?';
	}
	optarg = argv[optind++];        /* -b foo */
	return c;
}
