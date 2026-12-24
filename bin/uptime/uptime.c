/* uptime: time since boot and system load. */
#include <stdio.h>
#include <inix/sys.h>

int main(void)
{
	struct sys_sysinfo si;
	sys_sysinfo(&si);
	unsigned long s = si.uptime_ns / 1000000000ull;
	printf("up %lu:%02lu:%02lu, %u processes, %u threads, %u CPUs\n",
	       s / 3600, s / 60 % 60, s % 60, si.nprocs, si.nthreads, si.ncpus);
	return 0;
}
