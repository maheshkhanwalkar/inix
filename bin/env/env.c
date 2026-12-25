/*
 * env: run a program in a changed environment, or print it.
 *
 *   env [-i] [-u name]... [name=value]... [utility [arg ...]]
 *
 * -i starts from an empty environment, -u takes a name out of it, and
 * each name=value sets one.  Then the utility is run (found by PATH)
 * and env exits as it did; or, without one, env prints the environment.
 * There is no exec: the utility is spawned and waited for.  Exits 127
 * if it cannot be found, 126 if it cannot be run.
 */
#include <err.h>
#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

extern char **environ;

static char *empty[] = { NULL };

int main(int argc, char **argv)
{
	int c;

	while ((c = getopt(argc, argv, "+iu:")) != -1) {
		switch (c) {
		case 'i':
			environ = empty;
			break;
		case 'u':
			unsetenv(optarg);
			break;
		default:
			fprintf(stderr, "usage: env [-i] [-u name]... [name=value]... "
				"[utility [arg ...]]\n");
			return 125;
		}
	}
	/* (POSIX: a lone - is -i, as env was before it had options.) */
	if (optind < argc && strcmp(argv[optind], "-") == 0) {
		environ = empty;
		optind++;
	}
	for (; optind < argc && strchr(argv[optind], '='); optind++)
		if (putenv(argv[optind]) != 0)
			err(125, "%s", argv[optind]);
	if (optind == argc) {
		for (char **e = environ; *e; e++)
			puts(*e);
		return 0;
	}

	pid_t pid;
	int st, e = posix_spawnp(&pid, argv[optind], NULL, NULL, argv + optind, environ);
	if (e != 0) {
		errno = e;
		warn("%s", argv[optind]);
		return e == ENOENT ? 127 : 126;
	}
	/* The utility gets the terminal's signals; env waits for it. */
	signal(SIGINT, SIG_IGN);
	signal(SIGQUIT, SIG_IGN);
	while (waitpid(pid, &st, 0) < 0)
		if (errno != EINTR)
			err(125, "wait");
	return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}
