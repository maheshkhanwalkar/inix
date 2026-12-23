/* getpass: read a password from the terminal without showing it. */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <inix/tty.h>

#define PASS_MAX 128

/*
 * The prompt goes to standard error and the password is read from
 * standard input, in raw mode so that it is not echoed (backspace and
 * ^U still edit it).  Not on a terminal, it is read as a plain line.
 * Returns static storage, or NULL at end of file or on ^C.
 */
char *getpass(const char *prompt)
{
	static char pass[PASS_MAX];
	size_t len = 0;
	char c;

	fputs(prompt, stderr);
	fflush(stderr);
	if (tty_setraw(0, 1) < 0) {
		char *line = fgets(pass, sizeof(pass), stdin);
		fputc('\n', stderr);           /* what follows starts a line */
		if (!line)
			return NULL;
		pass[strcspn(pass, "\n")] = '\0';
		return pass;
	}
	for (;;) {
		if (read(0, &c, 1) != 1 || c == 3 || c == 4) {  /* EOF, ^C, ^D */
			len = (size_t)-1;
			break;
		}
		if (c == '\r' || c == '\n')
			break;
		if (c == 0x7f || c == '\b') {
			if (len > 0)
				len--;
		} else if (c == 0x15) {                         /* ^U */
			len = 0;
		} else if (len < sizeof(pass) - 1) {
			pass[len++] = c;
		}
	}
	tty_setraw(0, 0);
	fputc('\n', stderr);
	if (len == (size_t)-1) {
		explicit_bzero(pass, sizeof(pass));
		return NULL;
	}
	pass[len] = '\0';
	return pass;
}
