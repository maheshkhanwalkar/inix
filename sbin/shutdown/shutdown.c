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

/* How shutdown's arguments end the system, or -1 if they are wrong. */
static int parse(int argc, char **argv)
{
	if (argc < 2 || argc > 3 || (argc == 3 && strcmp(argv[2], "now") != 0))
		return -1;
	if (strcmp(argv[1], "-r") == 0)
		return RB_AUTOBOOT;
	if (strcmp(argv[1], "-h") == 0)
		return RB_HALT;
	if (strcmp(argv[1], "-p") == 0)
		return RB_POWEROFF;
	return -1;
}

int main(int argc, char **argv)
{
	const char *name = getprogname();
	int how;

	if (strcmp(name, "reboot") == 0)
		how = argc == 1 ? RB_AUTOBOOT : -1;
	else if (strcmp(name, "poweroff") == 0)
		how = argc == 1 ? RB_POWEROFF : -1;
	else
		how = parse(argc, argv);
	if (how < 0) {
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
