/*
 * nohup: run a command that goes on when the terminal hangs up.
 *
 *   nohup command [argument ...]
 *
 * The command ignores SIGHUP, as nohup does while it waits.  If
 * standard output is a terminal, it goes to nohup.out (or
 * $HOME/nohup.out if that cannot be made), and standard error with it
 * if that is a terminal too.  Exits as the command does; 126 if it
 * could not be run, 127 if it was not found.
 */
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <inix/spawn.h>

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: nohup command [argument ...]\n");
		return 127;
	}
	signal(SIGHUP, SIG_IGN);
	if (isatty(STDOUT_FILENO)) {
		const char *path = "nohup.out";
		char home[1024];
		int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0600);
		if (fd < 0 && getenv("HOME")) {
			snprintf(home, sizeof(home), "%s/nohup.out", getenv("HOME"));
			path = home;
			fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0600);
		}
		if (fd < 0)
			err(127, "cannot open nohup.out");
		fprintf(stderr, "nohup: output goes to %s\n", path);
		dup2(fd, STDOUT_FILENO);
		close(fd);
	}
	if (isatty(STDERR_FILENO))
		dup2(STDOUT_FILENO, STDERR_FILENO);

	int proc = spawnvp(argv[1], argv + 1,
			   &(struct spawn_opts){ .sigign = 1ull << (SIGHUP - 1) });
	if (proc < 0) {
		fprintf(stderr, "nohup: %s: %s\n", argv[1], strerror(-proc));
		return proc == -ENOENT ? 127 : 126;
	}
	int st = proc_wait(proc);
	return st < 0 ? 126 : WIFSIGNALED(st) ? 128 + WTERMSIG(st) : WEXITSTATUS(st);
}
