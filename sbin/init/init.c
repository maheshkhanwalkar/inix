/*
 * init: the first process.
 *
 * The kernel starts it from the initrd with device privileges and no
 * startup block, so its standard output goes to the kernel log.  It
 * will bring up the servers and drivers; for now it says hello.
 */
#include <stdio.h>
#include <unistd.h>
#include <inix/sys.h>

int main(int argc, char **argv)
{
	struct sysinfo si;

	sys_sysinfo(&si);
	printf("init: %s %s (%s), %u CPUs, %lu MiB free\n",
	       si.sysname, si.release, si.machine, si.ncpus,
	       (unsigned long)(si.mem_free >> 20));

	/* init must never exit. */
	for (;;)
		sleep(3600);
}
