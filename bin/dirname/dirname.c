/* dirname: a path less its last name. */
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv)
{
	if (argc != 2) {
		fprintf(stderr, "usage: dirname path\n");
		return 2;
	}
	char *s = argv[1];
	size_t len = strlen(s);

	while (len > 1 && s[len - 1] == '/')
		len--;                          /* trailing slashes, */
	while (len > 0 && s[len - 1] != '/')
		len--;                          /* the last name, */
	while (len > 1 && s[len - 1] == '/')
		len--;                          /* and the slashes before it */
	if (len == 0)
		puts(s[0] == '/' ? "/" : ".");
	else
		printf("%.*s\n", (int)len, s);
	return 0;
}
