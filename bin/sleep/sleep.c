/* sleep: wait for a number of seconds (fractions allowed: 0.5). */
#include <stdio.h>
#include <stdlib.h>
#include <inix/sys.h>

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: sleep seconds\n");
		return 1;
	}
	char *end;
	unsigned long sec = strtoul(argv[1], &end, 10), frac = 0, scale = 1000000000;
	if (*end == '.')
		for (end++; *end >= '0' && *end <= '9' && scale > 1; end++)
			frac += (*end - '0') * (scale /= 10);
	sys_sleep(sec * 1000000000ull + frac);
	return 0;
}
