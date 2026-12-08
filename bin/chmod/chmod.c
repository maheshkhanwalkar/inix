/*
 * chmod: change file modes.
 *   chmod 755 file...          octal
 *   chmod u+x,go-w file...     symbolic: [ugoa]* then + - or = then [rwxst]*
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* Apply a symbolic mode to 'mode'; false if it is malformed. */
static bool symbolic(const char *s, mode_t *mode)
{
	while (*s) {
		mode_t who = 0, perm = 0;
		for (; *s && strchr("ugoa", *s); s++)
			who |= *s == 'u' ? 04700 : *s == 'g' ? 02070 : *s == 'o' ? 01007 : 07777;
		if (!who) {                     /* all, less the umask, as BSD does */
			mode_t mask = umask(0);
			umask(mask);
			who = 07777 & ~mask;
		}
		char op = *s++;
		if (op != '+' && op != '-' && op != '=')
			return false;
		for (; *s && *s != ','; s++) {
			switch (*s) {
			case 'r': perm |= 0444; break;
			case 'w': perm |= 0222; break;
			case 'x': perm |= 0111; break;
			case 's': perm |= 06000; break;
			case 't': perm |= 01000; break;
			default: return false;
			}
		}
		perm &= who;
		if (op == '+')
			*mode |= perm;
		else if (op == '-')
			*mode &= ~perm;
		else
			*mode = (*mode & ~who) | perm;
		if (*s == ',')
			s++;
	}
	return true;
}

int main(int argc, char **argv)
{
	int status = 0;
	char *end;

	if (argc < 3) {
		fprintf(stderr, "usage: chmod mode file...\n");
		return 2;
	}
	unsigned long octal = strtoul(argv[1], &end, 8);
	bool is_octal = *end == '\0' && octal <= 07777;
	for (int i = 2; i < argc; i++) {
		struct stat st;
		mode_t mode = octal;
		if (!is_octal) {
			if (stat(argv[i], &st) < 0) {
				fprintf(stderr, "chmod: %s: %s\n", argv[i], strerror(errno));
				status = 1;
				continue;
			}
			mode = st.st_mode & 07777;
			if (!symbolic(argv[1], &mode)) {
				fprintf(stderr, "chmod: invalid mode: %s\n", argv[1]);
				return 2;
			}
		}
		if (chmod(argv[i], mode) < 0) {
			fprintf(stderr, "chmod: %s: %s\n", argv[i], strerror(errno));
			status = 1;
		}
	}
	return status;
}
