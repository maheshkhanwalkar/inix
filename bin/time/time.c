/*
 * time: how long a command takes.
 *
 *   time [-p] command [argument ...]
 *
 * Runs the command and then prints, on standard error, the time it
 * took and the CPU time it (and its children) had: "1.52 real 0.40 user
 * 0.00 sys", or with -p a line each, as POSIX has it.  The kernel keeps
 * one CPU time, given as user time: the time servers spend on the
 * command's behalf is theirs, so sys is 0.
 */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <inix/spawn.h>

int main(int argc, char **argv)
{
	int i = 1;
	int posix = 0;
	if (argc > 1 && !strcmp(argv[1], "-p")) {
		posix = 1;
		i++;
	}
	if (i < argc && !strcmp(argv[i], "--"))
		i++;
	if (i == argc) {
		fprintf(stderr, "usage: time [-p] command [argument ...]\n");
		return 2;
	}
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	int proc = spawnvp(argv[i], argv + i, NULL);
	if (proc < 0) {
		fprintf(stderr, "time: %s: %s\n", argv[i], strerror(-proc));
		return proc == -ENOENT ? 127 : 126;
	}
	/* (Interrupts are the command's to act on; we report and go.) */
	signal(SIGINT, SIG_IGN);
	signal(SIGQUIT, SIG_IGN);
	int st = proc_wait(proc);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	struct rusage ru;
	getrusage(RUSAGE_CHILDREN, &ru);
	double real = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;
	double user = ru.ru_utime.tv_sec + ru.ru_utime.tv_usec / 1e6;
	double sys = ru.ru_stime.tv_sec + ru.ru_stime.tv_usec / 1e6;
	if (posix)
		fprintf(stderr, "real %.2f\nuser %.2f\nsys %.2f\n", real, user, sys);
	else
		fprintf(stderr, "%10.2f real %10.2f user %10.2f sys\n", real, user, sys);
	return st < 0 ? 1 : WIFSIGNALED(st) ? 128 + WTERMSIG(st) : WEXITSTATUS(st);
}
