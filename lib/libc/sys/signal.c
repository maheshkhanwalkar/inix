/* Signals (see <sys/signal.h>). */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <inix/sys.h>
#include "../gen/fd.h"

void __sigreturn(void);         /* arch/<machine>/sigreturn.S */

const char *const sys_signame[NSIG] = {
	[SIGHUP] = "HUP", [SIGINT] = "INT", [SIGQUIT] = "QUIT", [SIGILL] = "ILL",
	[SIGTRAP] = "TRAP", [SIGABRT] = "ABRT", [SIGBUS] = "BUS", [SIGFPE] = "FPE",
	[SIGKILL] = "KILL", [SIGUSR1] = "USR1", [SIGSEGV] = "SEGV", [SIGUSR2] = "USR2",
	[SIGPIPE] = "PIPE", [SIGALRM] = "ALRM", [SIGTERM] = "TERM", [SIGCHLD] = "CHLD",
	[SIGCONT] = "CONT", [SIGSTOP] = "STOP", [SIGTSTP] = "TSTP", [SIGTTIN] = "TTIN",
	[SIGTTOU] = "TTOU", [SIGWINCH] = "WINCH", [SIGSTKFLT] = "STKFLT", [SIGURG] = "URG",
	[SIGXCPU] = "XCPU", [SIGXFSZ] = "XFSZ", [SIGVTALRM] = "VTALRM", [SIGPROF] = "PROF",
	[SIGIO] = "IO", [SIGPWR] = "PWR", [SIGSYS] = "SYS",
};

static const char *const descriptions[NSIG] = {
	[SIGHUP] = "Hangup", [SIGINT] = "Interrupt", [SIGQUIT] = "Quit",
	[SIGILL] = "Illegal instruction", [SIGTRAP] = "Trace trap", [SIGABRT] = "Abort trap",
	[SIGBUS] = "Bus error", [SIGFPE] = "Floating point exception", [SIGKILL] = "Killed",
	[SIGUSR1] = "User defined signal 1", [SIGSEGV] = "Segmentation fault",
	[SIGUSR2] = "User defined signal 2", [SIGPIPE] = "Broken pipe",
	[SIGALRM] = "Alarm clock", [SIGTERM] = "Terminated", [SIGCHLD] = "Child exited",
	[SIGCONT] = "Continued", [SIGSTOP] = "Stopped (signal)", [SIGTSTP] = "Stopped",
	[SIGTTIN] = "Stopped (tty input)", [SIGTTOU] = "Stopped (tty output)",
	[SIGWINCH] = "Window size changes", [SIGSTKFLT] = "Stack fault",
	[SIGURG] = "Urgent I/O condition", [SIGXCPU] = "CPU time limit exceeded",
	[SIGXFSZ] = "File size limit exceeded", [SIGVTALRM] = "Virtual timer expired",
	[SIGPROF] = "Profiling timer expired", [SIGIO] = "I/O possible",
	[SIGPWR] = "Power failure", [SIGSYS] = "Bad system call",
};

char *strsignal(int sig)
{
	static char unknown[24];
	if (sig > 0 && sig < NSIG && descriptions[sig])
		return (char *)descriptions[sig];
	snprintf(unknown, sizeof(unknown), "Unknown signal %d", sig);
	return unknown;
}

int kill(pid_t pid, int sig)
{
	return __seterr(sys_kill(pid, sig));
}

int raise(int sig)
{
	return kill(getpid(), sig);
}

int sigaction(int sig, const struct sigaction *act, struct sigaction *old)
{
	struct sigaction a;
	if (act) {
		a = *act;
		a.sa_restorer = __sigreturn;
		a.sa_flags |= SA_RESTORER;
		act = &a;
	}
	return __seterr(sys_sigaction(sig, act, old, sizeof(sigset_t)));
}

/* BSD semantics: the handler stays installed, and interrupted calls are made again. */
sighandler_t signal(int sig, sighandler_t handler)
{
	struct sigaction sa = { .sa_handler = handler, .sa_flags = SA_RESTART }, old;
	return sigaction(sig, &sa, &old) < 0 ? SIG_ERR : old.sa_handler;
}

int sigprocmask(int how, const sigset_t *set, sigset_t *old)
{
	return __seterr(sys_sigprocmask(how, set, old, sizeof(sigset_t)));
}

static int valid(int sig)
{
	return sig > 0 && sig < NSIG ? 0 : __seterr(-EINVAL);
}

int sigemptyset(sigset_t *set) { *set = 0; return 0; }
int sigfillset(sigset_t *set) { *set = ~(sigset_t)0; return 0; }

int sigaddset(sigset_t *set, int sig)
{
	if (valid(sig) < 0)
		return -1;
	*set |= (sigset_t)1 << (sig - 1);
	return 0;
}

int sigdelset(sigset_t *set, int sig)
{
	if (valid(sig) < 0)
		return -1;
	*set &= ~((sigset_t)1 << (sig - 1));
	return 0;
}

int sigismember(const sigset_t *set, int sig)
{
	return valid(sig) < 0 ? -1 : (int)((*set >> (sig - 1)) & 1);
}

int sigpending(sigset_t *set)
{
	return __seterr(sys_sigpending(set, sizeof(sigset_t)));
}

int sigsuspend(const sigset_t *mask)
{
	return __seterr(sys_sigsuspend(mask, sizeof(sigset_t)));
}

int pause(void)
{
	while (sys_sleep(~0ull >> 1) != -EINTR)
		;
	return __seterr(-EINTR);
}

pid_t getpgrp(void)
{
	return sys_getpgid(0);
}

pid_t getpgid(pid_t pid)
{
	return __seterr(sys_getpgid(pid));
}
