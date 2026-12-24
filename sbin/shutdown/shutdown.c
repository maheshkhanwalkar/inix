/*
 * shutdown: end the system cleanly (root only).
 *   shutdown -r [now]   restart
 *   shutdown -h [now]   halt
 *   shutdown -p [now]   power off
 *   reboot              shutdown -r
 *   poweroff            shutdown -p
 * One program, installed under the three names.  init unmounts every
 * file system first.
 */
#include <err.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/reboot.h>

#define WRONG 0                 /* (no RB_* we use is 0) */

/* How shutdown's arguments end the system (RB_*), or WRONG. */
static unsigned parse(int argc, char **argv)
{
	if (argc < 2 || argc > 3 || (argc == 3 && strcmp(argv[2], "now") != 0))
		return WRONG;
	if (strcmp(argv[1], "-r") == 0)
		return RB_AUTOBOOT;
	if (strcmp(argv[1], "-h") == 0)
		return RB_HALT_SYSTEM;
	if (strcmp(argv[1], "-p") == 0)
		return RB_POWER_OFF;
	return WRONG;
}

int main(int argc, char **argv)
{
	const char *slash = strrchr(argv[0], '/'), *name = slash ? slash + 1 : argv[0];
	unsigned how;

	if (strcmp(name, "reboot") == 0)
		how = argc == 1 ? RB_AUTOBOOT : WRONG;
	else if (strcmp(name, "poweroff") == 0)
		how = argc == 1 ? RB_POWER_OFF : WRONG;
	else
		how = parse(argc, argv);
	if (how == WRONG) {
		if (strcmp(name, "shutdown") == 0)
			fprintf(stderr, "usage: shutdown -r|-h|-p [now]\n");
		else
			fprintf(stderr, "usage: %s\n", name);
		return 2;
	}
	if (getuid() != 0)
		errx(1, "only root may do that");
	reboot(how);
	err(1, NULL);
}
