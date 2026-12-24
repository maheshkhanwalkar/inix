/*
 * ns: run a command in a namespace of its own (share/doc/namespaces.md),
 * and wait for it.  The command is found in our namespace, on $PATH.
 *
 *   ns command [arg...]                 layered on ours: what it mounts
 *                                       and binds is its own
 *   ns -n path [-n path]... command     with only those paths, each
 *                                       where it is in ours
 *   ns -j -n path... command            and in a process domain of its
 *                                       own (<sys/proc.h>): it sees and
 *                                       signals only its own processes,
 *                                       and its root is not the machine's
 *
 * -j needs -n: root in a domain is still root to the files it can name
 * (file systems know no domains), so a jail layered on our namespace
 * would leave it all of ours, /etc/shadow included.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <inix/server.h>
#include <inix/spawn.h>
#include <inix/sys.h>
#include <inix/sys/spawn.h>

#define MAX_PATHS 64

static int usage(void)
{
	fprintf(stderr, "usage: ns [-n path]... command [arg...]\n"
			"       ns -j -n path [-n path]... command [arg...]\n");
	return 2;
}

int main(int argc, char **argv)
{
	const char *paths[MAX_PATHS + 1];
	int npaths = 0, c;
	unsigned flags = 0;

	while ((c = getopt(argc, argv, "+jn:")) != -1) {
		if (c == 'j')
			flags |= SPAWN_ISOLATE;
		else if (c == 'n' && npaths < MAX_PATHS)
			paths[npaths++] = optarg;
		else
			return usage();
	}
	if (optind == argc || ((flags & SPAWN_ISOLATE) && !npaths))
		return usage();
	paths[npaths] = NULL;

	int ns = npaths ? ns_new(paths) : ns_fork();
	if (ns < 0) {
		fprintf(stderr, "ns: cannot make a namespace: %s\n", strerror(errno));
		return 1;
	}
	int proc = spawnvp(argv[optind], argv + optind,
			   &(struct spawn_opts){ .ns = ns, .flags = flags });
	sys_handle_close(ns);           /* (the command has its own) */
	if (proc < 0) {
		fprintf(stderr, "ns: %s: %s\n", argv[optind], strerror(-proc));
		return 127;
	}
	int status = proc_wait(proc);
	return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : WEXITSTATUS(status);
}
