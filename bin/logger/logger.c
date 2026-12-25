/*
 * logger: put messages in the system's log (syslogd(8)), as BSD's does.
 *
 *	logger [-is] [-f file] [-p priority] [-t tag] [message ...]
 *
 * The message is the arguments, or else each line of the file or of
 * the standard input.  The priority is facility.level (user.notice by
 * default); the tag our login name.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#define SYSLOG_NAMES
#include <syslog.h>

static void usage(void)
{
	fprintf(stderr, "usage: logger [-is] [-f file] [-p priority] [-t tag] [message ...]\n");
	exit(2);
}

static int lookup(const CODE *t, const char *name)
{
	for (; t->c_name; t++)
		if (strcmp(t->c_name, name) == 0)
			return t->c_val;
	return -1;
}

/* "facility.level", or a level alone (user's). */
static int priority(const char *s)
{
	char buf[64];
	snprintf(buf, sizeof(buf), "%s", s);
	char *dot = strchr(buf, '.');
	int fac = LOG_USER, level;
	if (dot) {
		*dot = '\0';
		if ((fac = lookup(facilitynames, buf)) < 0 || fac == INTERNAL_MARK)
			goto bad;
	}
	level = lookup(prioritynames, dot ? dot + 1 : buf);
	if (level < 0 || level == INTERNAL_NOPRI)
		goto bad;
	return fac | level;
bad:
	fprintf(stderr, "logger: %s: not a priority\n", s);
	exit(2);
}

int main(int argc, char **argv)
{
	int pri = LOG_USER | LOG_NOTICE, opt = 0, c;
	const char *tag = NULL;
	FILE *in = stdin;

	while ((c = getopt(argc, argv, "f:ip:st:")) != -1) {
		switch (c) {
		case 'f':
			if (!(in = fopen(optarg, "r"))) {
				fprintf(stderr, "logger: %s: %s\n", optarg, strerror(errno));
				return 1;
			}
			break;
		case 'i':
			opt |= LOG_PID;
			break;
		case 'p':
			pri = priority(optarg);
			break;
		case 's':
			opt |= LOG_PERROR;
			break;
		case 't':
			tag = optarg;
			break;
		default:
			usage();
		}
	}
	argv += optind;
	argc -= optind;

	if (!tag && !(tag = getlogin()))
		tag = "logger";
	openlog(tag, opt, 0);

	if (argc) {
		/* (syslog(3) sends 1024 bytes at most) */
		char msg[1024];
		size_t len = 0;
		for (int i = 0; i < argc && len < sizeof(msg); i++)
			len += snprintf(msg + len, sizeof(msg) - len, "%s%s", i ? " " : "", argv[i]);
		syslog(pri, "%s", msg);
	} else {
		char line[1024];
		while (fgets(line, sizeof(line), in)) {
			line[strcspn(line, "\n")] = '\0';
			if (line[0])
				syslog(pri, "%s", line);
		}
	}
	closelog();
	return 0;
}
