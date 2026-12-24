/* uname: system name.  -a: everything. */
#include <stdio.h>
#include <string.h>
#include <inix/sys.h>

int main(int argc, char **argv)
{
	struct sys_sysinfo si;
	sys_sysinfo(&si);
	if (argc > 1 && strcmp(argv[1], "-a") == 0)
		printf("%s %s %s (%u CPUs)\n", si.sysname, si.release, si.machine, si.ncpus);
	else if (argc > 1 && strcmp(argv[1], "-r") == 0)
		puts(si.release);
	else if (argc > 1 && strcmp(argv[1], "-m") == 0)
		puts(si.machine);
	else
		puts(si.sysname);
	return 0;
}
