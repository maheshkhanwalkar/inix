/*
 * kill: send a signal to processes.
 *   kill [-s name | -name | -number] pid...   (TERM if none is given)
 *   kill -l [status]                          list the signals, or name one
 * A negative pid is a process group, -1 is everything we may signal.
 */
#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* A signal by name ("TERM", "SIGTERM", any case) or number; -1 if neither. */
static int parse_signal(const char *s)
{
	char *end;
	long n = strtol(s, &end, 10);
	if (*s && *end == '\0')
		return n >= 0 && n < NSIG ? n : -1;
	if (strncasecmp(s, "SIG", 3) == 0)
		s += 3;
	for (int i = 1; i < NSIG; i++)
		if (sys_signame[i] && strcasecmp(s, sys_signame[i]) == 0)
			return i;
	return -1;
}

static int list(const char *status)
{
	if (status) {           /* the signal of an exit status such as 137, or a number */
		int n = atoi(status);
		n = n > 128 ? n - 128 : n;
		if (n <= 0 || n >= NSIG || !sys_signame[n]) {
			fprintf(stderr, "kill: unknown signal %s\n", status);
			return 1;
		}
		puts(sys_signame[n]);
		return 0;
	}
	for (int i = 1; i < NSIG; i++)
		if (sys_signame[i])
			printf("%2d %-5s %s\n", i, sys_signame[i], strsignal(i));
	return 0;
}

static int usage(void)
{
	fprintf(stderr, "usage: kill [-s signal | -signal] pid...\n       kill -l [status]\n");
	return 2;
}

int main(int argc, char **argv)
{
	int sig = SIGTERM, i = 1, status = 0;

	if (argc > 1 && strcmp(argv[1], "-l") == 0)
		return argc > 3 ? usage() : list(argc == 3 ? argv[2] : NULL);
	if (i < argc && strcmp(argv[i], "-s") == 0) {
		if (i + 1 >= argc || (sig = parse_signal(argv[i + 1])) < 0)
			return usage();
		i += 2;
	} else if (i < argc && argv[i][0] == '-' && strcmp(argv[i], "--") != 0 &&
		   !isdigit((unsigned char)argv[i][1])) {
		if ((sig = parse_signal(argv[i] + 1)) < 0) {
			fprintf(stderr, "kill: unknown signal %s\n", argv[i] + 1);
			return 1;
		}
		i++;
	} else if (i < argc && argv[i][0] == '-' && isdigit((unsigned char)argv[i][1]) &&
		   i + 1 < argc) {
		if ((sig = parse_signal(argv[i] + 1)) < 0) {    /* kill -9 pid */
			fprintf(stderr, "kill: unknown signal %s\n", argv[i] + 1);
			return 1;
		}
		i++;
	}
	if (i < argc && strcmp(argv[i], "--") == 0)
		i++;
	if (i >= argc)
		return usage();
	for (; i < argc; i++) {
		char *end;
		long pid = strtol(argv[i], &end, 10);
		if (!*argv[i] || *end) {
			fprintf(stderr, "kill: %s: not a process id\n", argv[i]);
			status = 1;
		} else if (kill(pid, sig) < 0) {
			fprintf(stderr, "kill: %s: %s\n", argv[i],
				errno == ESRCH ? "no such process" : strerror(errno));
			status = 1;
		}
	}
	return status;
}
