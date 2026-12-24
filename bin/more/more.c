/*
 * more: show text a screen at a time.
 *
 *   more [file ...]
 *
 * Space shows the next screen, Enter the next line, and q (or ^C)
 * quits.  Keys come from the terminal on standard error, so that more
 * can page what comes through a pipe on standard input.  When standard
 * output is not a terminal, more copies like cat.
 */
#include <err.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>

#define KEYS 2                  /* the terminal, for keys */

static bool paging;
static int cols = 80, rows = 25;
static int col;                 /* where output is on its line */
static int lines_left;          /* lines to show before the next prompt */

static struct termios keys_cooked;     /* the terminal as it was */

static void cooked(void)
{
	tcsetattr(KEYS, TCSANOW, &keys_cooked);
}

/* Keys as they are typed, without echo. */
static int raw(void)
{
	struct termios t;
	if (tcgetattr(KEYS, &keys_cooked) < 0)
		return -1;
	t = keys_cooked;
	t.c_lflag &= ~(ICANON | ECHO);
	return tcsetattr(KEYS, TCSANOW, &t);
}

static void quit(int sig)
{
	(void)sig;
	cooked();
	_exit(0);
}

/*
 * Wait at the prompt for a key: how many lines to show next (0: quit).
 * 'percent' is how far into the file, or -1 if not known.
 */
static int prompt(int percent)
{
	char key;

	fflush(stdout);
	if (percent >= 0)
		fprintf(stderr, "\033[7m--More--(%d%%)\033[0m", percent);
	else
		fputs("\033[7m--More--\033[0m", stderr);
	for (;;) {
		if (read(KEYS, &key, 1) != 1)
			return 0;
		fputs("\r\033[K", stderr);      /* erase the prompt */
		switch (key) {
		case ' ':
			return rows - 1;
		case '\r':
		case '\n':
			return 1;
		case 'q':
		case 'Q':
		case 0x03:              /* ^C (raw mode sends no signal) */
			return 0;
		}
	}
}

/* One character out, counting screen lines; false to stop. */
static bool put(int c, int percent)
{
	if (!paging) {
		putchar(c);
		return true;
	}
	if (lines_left == 0 && (lines_left = prompt(percent)) == 0)
		return false;
	putchar(c);
	/* An escape sequence (colours, bold: man's) takes no room: ESC [ ... final byte. */
	static enum { PLAIN, ESC, CSI } esc;
	if (esc == ESC) {
		esc = c == '[' ? CSI : PLAIN;
		return true;
	}
	if (esc == CSI) {
		if (c >= 0x40 && c <= 0x7e)
			esc = PLAIN;
		return true;
	}
	if (c == '\033')
		esc = ESC;
	else if (c == '\t')
		col = (col + 8) & ~7;
	else if (c == '\b')
		col -= col > 0;
	else if (c != '\n' && c >= 0x20)
		col++;
	if (c == '\n' || col >= cols) {
		col = 0;
		lines_left--;
	}
	return true;
}

static bool page(FILE *f, off_t size)
{
	off_t done = 0;
	int c;

	while ((c = getc(f)) != EOF) {
		done++;
		if (!put(c, size > 0 ? (int)(done * 100 / size) : -1))
			return false;
	}
	return true;
}

int main(int argc, char **argv)
{
	int status = 0;

	paging = isatty(1) && isatty(KEYS);
	if (paging) {
		struct winsize ws;
		if (ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_col && ws.ws_row) {
			cols = ws.ws_col;
			rows = ws.ws_row;
		}
		lines_left = rows - 1;
		signal(SIGTERM, quit);
		signal(SIGHUP, quit);
		if (raw() < 0)
			paging = false;
	}
	if (argc == 1) {
		page(stdin, -1);
	} else {
		for (int i = 1; i < argc; i++) {
			FILE *f = fopen(argv[i], "r");
			struct stat st;
			if (!f) {
				fflush(stdout);
				warn("%s", argv[i]);
				status = 1;
				continue;
			}
			if (argc > 2) {          /* a header for each file */
				char head[300];
				snprintf(head, sizeof(head), "::::::::::::::\n%s\n::::::::::::::\n", argv[i]);
				bool go = true;
				for (char *p = head; *p && go; p++)
					go = put(*p, -1);
				if (!go) {
					fclose(f);
					break;
				}
			}
			bool go = page(f, fstat(fileno(f), &st) == 0 ? st.st_size : -1);
			fclose(f);
			if (!go)
				break;
		}
	}
	fflush(stdout);
	if (paging)
		cooked();
	return status;
}
