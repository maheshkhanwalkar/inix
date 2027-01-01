/*
 * The terminal line discipline, for servers that have terminals (the
 * console, pty): what a terminal's reader sees of what is typed
 * (libtty).
 *
 * In cooked mode (the default) input is edited a line at a time: echo,
 * backspace, ^U (erase line), ^D (end of file), ^C (discard line); a
 * read returns at most one line, and ^C, ^\ and ^Z send SIGINT, SIGQUIT
 * and SIGTSTP to the foreground process group (which the shell sets).
 * In raw mode bytes are passed through.  Readers that find no input
 * wait: their reply is sent when it comes.  Only the foreground process
 * group reads: others are sent SIGTTIN (which stops them) and their
 * reads wait until they are foreground.  For epoll a terminal is always
 * writable, and readable when a read would not wait.
 *
 * The server owns writing (where output goes, and whether a writer
 * waits) and counting opens; the line discipline does the rest of the
 * file protocol.  It keeps whether output's newlines are to be \r\n
 * (termios's OPOST and ONLCR, on unless a program turns them off), for
 * a server whose output goes to a terminal emulator (pty), which then
 * does it, echo too; the console's screen takes a newline as \r\n
 * anyway.
 */
#ifndef _INIX_LDISC_H_
#define _INIX_LDISC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <inix/ipc.h>
#include <inix/server.h>

#define LDISC_INPUT     4096
#define LDISC_LINE      256
#define LDISC_READERS   32

struct ldisc_reader {
	uint64_t token;
	size_t max;
	int pgid;                       /* the reader's process group */
	int sid;                        /* ... and session */
};

struct ldisc {
	/* What the server gives. */
	void (*echo)(struct ldisc *t, const char *s, size_t len);
	void *arg;
	int dev;                        /* st_rdev */
	int cols, rows;

	/* Input that is ready to be read: a ring buffer. */
	char input[LDISC_INPUT];
	size_t in_head, in_tail;        /* read at tail, write at head */
	int pending_eofs;               /* ^D on an empty line: reads return 0 */

	/* The line being edited (cooked mode). */
	char line[LDISC_LINE];
	size_t line_len;
	bool raw;
	bool onlcr;                     /* output's \n is \r\n (the server does it) */
	int esc_state;                  /* swallowing an escape sequence */
	int fg_pgrp;                    /* foreground process group, 0: none */
	int sid;                        /* the session of whoever set it */
	bool hungup;                    /* the other side is gone: reads end */

	struct ldisc_reader readers[LDISC_READERS];
	int nreaders;
	struct watchers watchers;       /* pollers */
};

/* A terminal, cooked, of cols x rows, whose echo goes to echo(). */
void ldisc_init(struct ldisc *t, void (*echo)(struct ldisc *t, const char *s, size_t len),
		void *arg, int dev, int cols, int rows);

/* Bytes typed. */
void ldisc_input(struct ldisc *t, const char *buf, size_t len);

/*
 * A file request on the terminal: FILE_READ (which waits), FILE_POLL,
 * FILE_STAT and FILE_IOCTL (IOCTL_TTY_*); -ENOSYS for the others.
 */
long ldisc_request(struct ldisc *t, struct ipc_msg *req, struct ipc_msg *reply);

/* After each message: answer the readers (and wake the pollers) it may let in. */
void ldisc_serve(struct ldisc *t);

/* The terminal is cols x rows now: SIGWINCH for the foreground, if that is new. */
void ldisc_resize(struct ldisc *t, int cols, int rows);

/* The other side has gone: SIGHUP for the foreground, and reads end. */
void ldisc_hangup(struct ldisc *t);

#endif
