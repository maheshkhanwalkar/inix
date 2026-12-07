/* ps: list processes. */
#include <stdio.h>
#include <inix/sys.h>

int main(void)
{
	struct proc_info pi;
	long pid = 0;

	printf("%5s %5s %4s %8s  %s\n", "PID", "PPID", "THR", "MEM(K)", "NAME");
	while ((pid = sys_proc_info(pid, &pi)) > 0) {
		printf("%5d %5d %4u %8lu  %s%s\n", pi.pid, pi.ppid, pi.nthreads,
		       (unsigned long)(pi.mem >> 10), pi.name,
		       pi.flags & 0x4 ? " <zombie>" : "");
	}
	return 0;
}
