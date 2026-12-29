/*
 * Signals: what the kernel and user space share (<signal.h> adds the
 * C library's functions).  Numbers, flags and structures are Linux's
 * (x86-64), so that its C libraries' code fits as it is.
 *
 * A signal is sent to a process (kill) or to one of its threads (tkill);
 * a process's is taken by any of its threads that does not block it, on
 * its way back to user mode, and a thread waiting in the kernel stops
 * waiting (EINTR).  Each signal is ignored, caught by a handler, or has
 * its default action: terminating the process (and for some, such as
 * SIGSEGV and SIGABRT, dumping its core: <sys/core.h>); nothing (SIGCHLD,
 * SIGCONT, SIGURG, SIGWINCH); or stopping it (SIGSTOP, SIGTSTP, SIGTTIN,
 * SIGTTOU), until SIGCONT, which always continues a stopped process.
 * SIGKILL and SIGSTOP cannot be caught, ignored or blocked.  A signal
 * sent again while it is pending is pending once (the real-time ones
 * too: they are not queued).
 *
 * A handler interrupts a call that waits (read, write, wait, ...), which
 * fails with EINTR, unless it was installed with SA_RESTART: then the
 * call is made again once the handler returns.  (Sleeping is never made
 * again.)  Stopping and continuing do not interrupt anything.
 */
#ifndef _SYS_SIGNAL_H_
#define _SYS_SIGNAL_H_

#include <stddef.h>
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
#define SIGSTKFLT 16
#define SIGCHLD   17            /* a child exited or stopped (ignored by default) */
#define SIGCONT   18            /* continue if stopped */
#define SIGSTOP   19            /* stop */
#define SIGTSTP   20            /* stop: ^Z on the console */
#define SIGTTIN   21            /* stop: a background job read the terminal */
#define SIGTTOU   22            /* stop: (a background job's terminal output) */
#define SIGURG    23            /* (ignored by default) */
#define SIGXCPU   24
#define SIGXFSZ   25
#define SIGVTALRM 26
#define SIGPROF   27
#define SIGWINCH  28            /* the terminal changed size (ignored by default) */
#define SIGIO     29
#define SIGPWR    30
#define SIGSYS    31
#define SIGRTMIN  32            /* the real-time signals (the C library keeps a few) */
#define SIGRTMAX  64
#define NSIG      65            /* signals are 1 to NSIG - 1 */

typedef uint64_t sigset_t;      /* bit n - 1: signal n */

/*
 * What a timer does when it expires (SYS_timer_create): send a signal
 * to the process, or to one of its threads, or nothing.  (Linux's
 * kernel form of struct sigevent.)
 */
struct ksigevent {
	uint64_t sigev_value;   /* the signal's si_value */
	int sigev_signo;
	int sigev_notify;       /* SIGEV_* */
	int sigev_tid;          /* SIGEV_THREAD_ID: the thread */
};

#define SIGEV_SIGNAL    0
#define SIGEV_NONE      1
#define SIGEV_THREAD_ID 4
/* Inix's: no signal, but the expirations counted, for libc's timerfd
 * (SYS_timer_take, SYS_timer_watch). */
#define SIGEV_COUNT     0x100

#define SIG_DFL   ((void (*)(int))0)
#define SIG_IGN   ((void (*)(int))1)
#define SIG_ERR   ((void (*)(int))-1)

/* What a handler installed with SA_SIGINFO is told about a signal. */
typedef struct {
	int si_signo;
	int si_errno;
	int si_code;            /* SI_* (sent), or the fault's */
	union {
		char __pad[128 - 4 * sizeof(int)];
		struct {
			int si_pid;     /* the sender */
			uint32_t si_uid;
		};
		struct {
			int si_timerid;         /* SI_TIMER: the timer */
			int si_overrun;         /* its expiries while this was pending */
			uint64_t si_value;      /* its sigev_value */
		};
		void *si_addr;          /* the faulting address (SIGSEGV, SIGBUS) */
	};
} siginfo_t;

#define SI_USER     0           /* kill */
#define SI_KERNEL   0x80        /* the kernel (SIGCHLD, SIGPIPE, ...) */
#define SI_TIMER    (-2)        /* a timer (SYS_timer_create) expired */
#define SI_TKILL    (-6)        /* tkill */
#define SEGV_MAPERR 1           /* SIGSEGV: nothing is mapped there */
#define SEGV_ACCERR 2           /* SIGSEGV: no permission */
#define BUS_ADRALN  1           /* SIGBUS: a misaligned address */
#define BUS_ADRERR  2           /* SIGBUS: no memory to be had for the page */
#define ILL_ILLOPN  2           /* SIGILL: an illegal operand */
#define FPE_INTDIV  1           /* SIGFPE: integer division by zero */
#define TRAP_BRKPT  1           /* SIGTRAP: a breakpoint */

/* The system call's sigaction (the C library's may differ). */
struct sigaction {
	union {
		void (*sa_handler)(int);
		void (*sa_sigaction)(int, siginfo_t *, void *);
	};
	unsigned long sa_flags; /* SA_* */
	void (*sa_restorer)(void);      /* returns from the handler: libc sets it */
	sigset_t sa_mask;       /* blocked as well while the handler runs */
};

#define SA_NOCLDSTOP 0x00000001 /* SIGCHLD: not when a child stops */
#define SA_SIGINFO   0x00000004 /* handler(sig, siginfo_t *, ucontext_t *) */
#define SA_RESTORER  0x04000000 /* sa_restorer is set (it must be) */
#define SA_ONSTACK   0x08000000 /* run on the alternate stack (sigaltstack) */
#define SA_RESTART   0x10000000 /* make an interrupted call again */
#define SA_NODEFER   0x40000000 /* do not block the signal in its handler */
#define SA_RESETHAND 0x80000000 /* back to SIG_DFL once caught */

/* sigprocmask */
#define SIG_BLOCK    0
#define SIG_UNBLOCK  1
#define SIG_SETMASK  2

/* An alternate stack for handlers (sigaltstack). */
typedef struct {
	void *ss_sp;
	int ss_flags;           /* SS_* */
	size_t ss_size;
} stack_t;

#define SS_ONSTACK   1          /* (got) we are running on it */
#define SS_DISABLE   2          /* (set and got) there is none */
#define MINSIGSTKSZ  2048

#endif
