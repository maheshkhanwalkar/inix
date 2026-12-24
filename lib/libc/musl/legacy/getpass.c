/*
 * getpass: read a password from the terminal without showing it.
 *
 * Not from /dev/tty, as musl's does (it is there only in a session):
 * the prompt goes to standard error and the password is read from
 * standard input, so that it may be piped in, with the terminal raw (no
 * echo, which a terminal only drops in raw mode; backspace and ^U still
 * edit what was typed).  Not on a terminal, it is read as a plain line.
 * Returns static storage, or NULL at end of file or on ^C.
 */
#include <stdio.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#define PASS_MAX 128

char *getpass(const char *prompt)
{
	static char pass[PASS_MAX];
	struct termios old, raw;
	size_t len = 0;
	char c;

	fputs(prompt, stderr);
	fflush(stderr);
	if (tcgetattr(0, &old) < 0) {
		char *line = fgets(pass, sizeof(pass), stdin);
		fputc('\n', stderr);           /* what follows starts a line */
		if (!line)
			return NULL;
		pass[strcspn(pass, "\n")] = '\0';
		return pass;
	}
	raw = old;
	raw.c_lflag &= ~(ICANON | ECHO | ISIG);
	tcsetattr(0, TCSAFLUSH, &raw);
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
	tcsetattr(0, TCSAFLUSH, &old);
	fputc('\n', stderr);
	if (len == (size_t)-1) {
		explicit_bzero(pass, sizeof(pass));
		return NULL;
	}
	pass[len] = '\0';
	return pass;
}
