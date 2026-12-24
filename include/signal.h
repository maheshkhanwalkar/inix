#ifndef _SIGNAL_H_
#define _SIGNAL_H_

#include <sys/signal.h>
#include <sys/types.h>

typedef void (*sighandler_t)(int);
typedef int sig_atomic_t;

int kill(pid_t pid, int sig);
int raise(int sig);
sighandler_t signal(int sig, sighandler_t handler);
int sigaction(int sig, const struct sigaction *act, struct sigaction *old);
int sigprocmask(int how, const sigset_t *set, sigset_t *old);
int sigpending(sigset_t *set);
int sigsuspend(const sigset_t *mask);

int sigemptyset(sigset_t *set);
int sigfillset(sigset_t *set);
int sigaddset(sigset_t *set, int sig);
int sigdelset(sigset_t *set, int sig);
int sigismember(const sigset_t *set, int sig);

/* Signal names without "SIG" ("INT"), NULL for unused numbers (BSD). */
extern const char *const sys_signame[NSIG];

#endif
