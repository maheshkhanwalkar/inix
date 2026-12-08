/*
 * shutdown: end the system cleanly (root only).
 *   shutdown -r [now]   restart
 *   shutdown -h [now]   halt
 *   shutdown -p [now]   power off
 * init unmounts every file system first.  See also reboot and poweroff.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/reboot.h>

int main(int argc, char **argv)
{
	int how = -1;

	if (argc >= 2 && argc <= 3 && (argc == 2 || strcmp(argv[2], "now") == 0)) {
		if (strcmp(argv[1], "-r") == 0)
			how = RB_AUTOBOOT;
		else if (strcmp(argv[1], "-h") == 0)
			how = RB_HALT;
		else if (strcmp(argv[1], "-p") == 0)
			how = RB_POWEROFF;
	}
	if (how < 0) {
		fprintf(stderr, "usage: shutdown -r|-h|-p [now]\n");
		return 2;
	}
	if (getuid() != 0) {
		fprintf(stderr, "shutdown: only root may do that\n");
		return 1;
	}
	reboot(how);
	fprintf(stderr, "shutdown: %s\n", strerror(errno));
	return 1;
}
