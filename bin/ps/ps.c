/* ps: list processes, with their process group and user. */
#include <pwd.h>
#include <stdio.h>
#include <inix/sys.h>

int main(void)
{
	struct proc_info pi;
	long pid = 0;

	printf("%5s %5s %5s %-8s %4s %8s  %s\n", "PID", "PPID", "PGID", "USER", "THR", "MEM(K)",
	       "NAME");
	while ((pid = sys_proc_info(pid, &pi)) > 0) {
		struct passwd *pw = getpwuid(pi.uid);
		char user[16];
		if (pw)
			snprintf(user, sizeof(user), "%s", pw->pw_name);
		else
			snprintf(user, sizeof(user), "%u", pi.uid);
		printf("%5d %5d %5d %-8s %4u %8lu  %s%s\n", pi.pid, pi.ppid, pi.pgid, user,
		       pi.nthreads, (unsigned long)(pi.mem >> 10), pi.name,
		       pi.flags & PI_ZOMBIE ? " <zombie>" : "");
	}
	return 0;
}
