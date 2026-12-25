/*
 * echo: print the arguments.  -n: no newline; -e: backslash escapes
 * (\n \t \\ \a \b \e \f \r \v \0NNN, and \c: stop); -E: none (the
 * default).  The shell's builtin does the same.
 */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

/* Print s with its escapes; false after \c. */
static bool escaped(const char *s)
{
	for (; *s; s++) {
		if (*s != '\\' || !s[1]) {
			putchar(*s);
			continue;
		}
		switch (*++s) {
		case 'n': putchar('\n'); break;
		case 't': putchar('\t'); break;
		case 'r': putchar('\r'); break;
		case 'a': putchar('\a'); break;
		case 'b': putchar('\b'); break;
		case 'f': putchar('\f'); break;
		case 'v': putchar('\v'); break;
		case 'e': putchar('\033'); break;
		case '\\': putchar('\\'); break;
		case 'c': return false;
		case '0': {
			int v = 0;
			for (int d = 0; d < 3 && s[1] >= '0' && s[1] <= '7'; d++)
				v = v * 8 + (*++s - '0');
			putchar(v);
			break;
		}
		default:
			putchar('\\');
			putchar(*s);
			break;
		}
	}
	return true;
}

int main(int argc, char **argv)
{
	bool newline = true, esc = false;
	int i = 1;

	for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
		const char *o = argv[i] + 1;
		if (strspn(o, "neE") != strlen(o))
			break;
		for (; *o; o++) {
			if (*o == 'n')
				newline = false;
			else
				esc = *o == 'e';
		}
	}
	for (; i < argc; i++) {
		if (esc) {
			if (!escaped(argv[i]))
				return 0;
		} else {
			fputs(argv[i], stdout);
		}
		if (i + 1 < argc)
			putchar(' ');
	}
	if (newline)
		putchar('\n');
	return ferror(stdout) || fflush(stdout) == EOF;
}
