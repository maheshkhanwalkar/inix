/* yes: print a line ("y", or the arguments) until stopped. */
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv)
{
	char line[4096];
	size_t len = 0;

	if (argc < 2) {
		strcpy(line, "y\n");
		len = 2;
	}
	for (int i = 1; i < argc; i++) {
		int n = snprintf(line + len, sizeof(line) - len, "%s%s", argv[i],
				 i + 1 < argc ? " " : "\n");
		if (n < 0 || (size_t)n >= sizeof(line) - len) {
			fprintf(stderr, "yes: too long\n");
			return 1;
		}
		len += n;
	}
	/* Whole lines, a buffer's worth at a time. */
	char buf[8192];
	size_t fill = 0;
	while (fill + len <= sizeof(buf)) {
		memcpy(buf + fill, line, len);
		fill += len;
	}
	while (fwrite(buf, 1, fill, stdout) == fill)
		;
	return 1;                               /* (the reader went away) */
}
