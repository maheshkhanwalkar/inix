/*
 * dmesg: print the kernel's message buffer.
 *
 *	dmesg [-v] [-n level]
 *
 * Its records (<inix/sys/klog.h>) are the kernel's lines and those of
 * the system's servers and drivers.  -v shows when each was written
 * (seconds since boot), by which process and at what level; -n sets the
 * level the consoles show records at (root alone).
 */
#include <err.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#define SYSLOG_NAMES
#include <syslog.h>
#include <inix/sys.h>

static const char *level_name(int level)
{
	for (const CODE *c = prioritynames; c->c_name; c++)
		if (c->c_val == level)
			return c->c_name;
	return "?";
}

static int level_number(const char *s)
{
	char *end;
	long n = strtol(s, &end, 10);
	if (*s && !*end)
		return n >= 0 && n <= LOG_DEBUG ? n : -1;
	for (const CODE *c = prioritynames; c->c_name; c++)
		if (strcmp(c->c_name, s) == 0 && c->c_val != INTERNAL_NOPRI)
			return c->c_val;
	return -1;
}

static void show(const struct klog_rec *r, bool verbose)
{
	if (verbose)
		printf("[%5llu.%06llu] %s[%d] %s: ", (unsigned long long)(r->time / 1000000000),
		       (unsigned long long)(r->time % 1000000000 / 1000), r->name, r->pid,
		       level_name(KLOG_LEVEL(r->pri)));
	printf("%.*s\n", (int)r->len, r->text);
}

int main(int argc, char **argv)
{
	static char buf[65536] __attribute__((aligned(KLOG_ALIGN)));
	bool verbose = false;
	uint64_t seq = 0;
	long n;
	int c;

	while ((c = getopt(argc, argv, "vn:")) != -1) {
		switch (c) {
		case 'v':
			verbose = true;
			break;
		case 'n': {
			int level = level_number(optarg);
			if (level < 0)
				errx(1, "%s: not a level", optarg);
			if (sys_klog_level(level) < 0)
				errx(1, "cannot set the consoles' level (only root may)");
			return 0;
		}
		default:
			fprintf(stderr, "usage: dmesg [-v] [-n level]\n");
			return 1;
		}
	}
	while ((n = sys_klog_read(buf, sizeof(buf), &seq)) > 0) {
		const struct klog_rec *r = (const void *)buf, *end = (const void *)(buf + n);
		for (; r < end; r = KLOG_NEXT(r))
			show(r, verbose);
	}
	if (n < 0)
		errx(1, "cannot read the kernel's message buffer");
	return 0;
}
