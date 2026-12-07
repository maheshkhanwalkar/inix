/* Terminal control (Inix specific; there is no termios yet). */
#ifndef _INIX_TTY_H_
#define _INIX_TTY_H_

/* Size of the terminal in characters. */
int tty_getsize(int fd, int *cols, int *rows);

/*
 * Raw mode: reads return keys as they are typed, without echo or line
 * editing.  Cooked mode (the default) delivers whole edited lines.
 */
int tty_setraw(int fd, int raw);

#endif
