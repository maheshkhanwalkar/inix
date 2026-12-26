/*
 * daemon: musl's, without its forks.  A fork's child here runs in its
 * parent until it execs or exits (lib/libc/syscall/vfork.c), so the
 * daemon would run as its parent's child to its end: it goes on as the
 * same process instead, in its directory and with /dev/null for its
 * standard files.  (Started in the background, with &, it is apart.)
 */
#include <fcntl.h>
#include <unistd.h>

int daemon(int nochdir, int noclose)
{
	if (!nochdir && chdir("/"))
		return -1;
	if (!noclose) {
		int fd, failed = 0;
		if ((fd = open("/dev/null", O_RDWR)) < 0)
			return -1;
		if (dup2(fd, 0) < 0 || dup2(fd, 1) < 0 || dup2(fd, 2) < 0)
			failed++;
		if (fd > 2)
			close(fd);
		if (failed)
			return -1;
	}
	return 0;
}
