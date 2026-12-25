/* basename: a path's last name, less a suffix if given. */
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv)
{
	if (argc < 2 || argc > 3) {
		fprintf(stderr, "usage: basename path [suffix]\n");
		return 2;
	}
	char *s = argv[1];
	size_t len = strlen(s);

	while (len > 1 && s[len - 1] == '/')
		len--;                          /* ("a/b/" is b) */
	s[len] = '\0';
	char *slash = strrchr(s, '/');
	if (slash && slash[1])
		s = slash + 1;
	len = strlen(s);
	if (argc == 3) {
		size_t sl = strlen(argv[2]);
		if (sl < len && strcmp(s + len - sl, argv[2]) == 0)
			s[len - sl] = '\0';
	}
	puts(s);
	return 0;
}
