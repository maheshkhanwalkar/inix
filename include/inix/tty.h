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

/*
 * Pseudo-terminals: a master, which a terminal emulator reads (what is
 * written on the terminal) and writes (what is typed on it), and the
 * slave, the terminal, for a shell.  The master says the terminal's
 * size (the foreground gets SIGWINCH); when it is closed the slave
 * hangs up.
 */
int pty_open(int *master, int *slave);
int tty_setsize(int fd, int cols, int rows);

#endif
