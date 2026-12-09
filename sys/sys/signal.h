/*
 * Signals: what the kernel and user space share (<signal.h> adds the
 * C library's functions).
 *
 * A signal is sent to a process (kill) or to every process of a group;
 * any of its threads that does not block it takes it, on its way back to
 * user mode, and a thread waiting in the kernel stops waiting (EINTR).
 * Each signal is ignored, caught by a handler, or has its default
 * action: terminating the process; nothing (SIGCHLD, SIGCONT, SIGWINCH);
 * or stopping it (SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU), until SIGCONT,
 * which always continues a stopped process.  SIGKILL and SIGSTOP cannot
 * be caught, ignored or blocked.
 *
 * A handler interrupts a call that waits (read, write, wait, ...), which
 * fails with EINTR, unless it was installed with SA_RESTART: then the
 * call is made again once the handler returns.  (Sleeping is never made
 * again.)  Stopping and continuing do not interrupt anything.
 */
#ifndef _SYS_SIGNAL_H_
#define _SYS_SIGNAL_H_

#include <stdint.h>

#define SIGHUP     1
#define SIGINT     2            /* ^C on the console */
#define SIGQUIT    3            /* ^\ on the console */
#define SIGILL     4
#define SIGTRAP    5
#define SIGABRT    6
#define SIGBUS     7
#define SIGFPE     8
#define SIGKILL    9
#define SIGUSR1   10
#define SIGSEGV   11
#define SIGUSR2   12
#define SIGPIPE   13
#define SIGALRM   14
#define SIGTERM   15
#define SIGCHLD   17            /* a child exited or stopped (ignored by default) */
#define SIGCONT   18            /* continue if stopped */
#define SIGSTOP   19            /* stop */
#define SIGTSTP   20            /* stop: ^Z on the console */
#define SIGTTIN   21            /* stop: a background job read the terminal */
#define SIGTTOU   22            /* stop: (a background job's terminal output) */
#define SIGWINCH  28            /* the terminal changed size (ignored by default) */
#define NSIG      32            /* signals are 1 to NSIG - 1 */

typedef uint64_t sigset_t;      /* bit n: signal n */

#define SIG_DFL   ((void (*)(int))0)
#define SIG_IGN   ((void (*)(int))1)
#define SIG_ERR   ((void (*)(int))-1)

struct sigaction {
	void (*sa_handler)(int);
	sigset_t sa_mask;       /* blocked as well while the handler runs */
	int sa_flags;           /* SA_* */
	void (*sa_restorer)(void);      /* returns from the handler: libc sets it */
};

#define SA_RESETHAND 0x1        /* back to SIG_DFL once caught */
#define SA_NODEFER   0x2        /* do not block the signal in its handler */
#define SA_RESTART   0x4        /* make an interrupted call again */
#define SA_NOCLDSTOP 0x8        /* SIGCHLD: not when a child stops */

/* sigprocmask */
#define SIG_BLOCK    0
#define SIG_UNBLOCK  1
#define SIG_SETMASK  2

#endif
