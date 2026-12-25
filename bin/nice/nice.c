/*
 * nice: run a command less urgently.
 *
 *   nice [-n increment] command [argument ...]
 *
 * The increment (10 if not given) runs from 0, the usual, to 19, the
 * least urgent: the command gets the scheduler's priority 16 to 30
 * (see /proc/N/status), and its children keep it.  Running more
 * urgently than usual is for drivers and servers only, so a negative
 * increment is refused.
 */
#include <err.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <inix/spawn.h>
#include <inix/sys.h>

#define PRIO_USUAL 16
#define PRIO_LEAST 30

int main(int argc, char **argv)
{
	long inc = 10;
	int c;
	while ((c = getopt(argc, argv, "+n:")) != -1) {
		char *end;
		if (c != 'n' || (inc = strtol(optarg, &end, 10), *end || !*optarg)) {
			fprintf(stderr, "usage: nice [-n increment] command [argument ...]\n");
			return 125;
		}
	}
	if (optind == argc) {
		fprintf(stderr, "usage: nice [-n increment] command [argument ...]\n");
		return 125;
	}
	if (inc < 0)
		errx(125, "only drivers and servers run more urgently than usual");
	if (inc > 19)
		inc = 19;
	/* 0..19 onto the priorities 16..30. */
	int prio = PRIO_USUAL + (inc * (PRIO_LEAST - PRIO_USUAL) + 18) / 19;

	int proc = spawnvp(argv[optind], argv + optind, &(struct spawn_opts){ .priority = prio });
	if (proc < 0) {
		warnx("%s: %s", argv[optind], strerror(-proc));
		return proc == -ENOENT ? 127 : 126;
	}
	int st = proc_wait(proc);
	return st < 0 ? 1 : WIFSIGNALED(st) ? 128 + WTERMSIG(st) : WEXITSTATUS(st);
}
