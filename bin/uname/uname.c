/*
 * uname: the system's name.
 *
 *   uname [-amnrs]
 *
 * -s the system (the default), -n the host's name (hostname(1)), -r the
 * release, -m the machine; -a all of them, and the number of CPUs.
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/utsname.h>
#include <inix/sys.h>

int main(int argc, char **argv)
{
	int c, all = 0, sys = 0, node = 0, rel = 0, mach = 0;
	while ((c = getopt(argc, argv, "amnrs")) != -1) {
		switch (c) {
		case 'a': all = 1; break;
		case 'm': mach = 1; break;
		case 'n': node = 1; break;
		case 'r': rel = 1; break;
		case 's': sys = 1; break;
		default:
			fprintf(stderr, "usage: uname [-amnrs]\n");
			return 2;
		}
	}
	struct utsname u;
	struct sys_sysinfo si;
	uname(&u);
	sys_sysinfo(&si);
	if (all) {
		printf("%s %s %s %s (%u CPUs)\n", u.sysname, u.nodename, u.release, u.machine,
		       si.ncpus);
		return 0;
	}
	if (!node && !rel && !mach)
		sys = 1;
	const char *parts[] = { sys ? u.sysname : NULL, node ? u.nodename : NULL,
				rel ? u.release : NULL, mach ? u.machine : NULL };
	int n = 0;
	for (int i = 0; i < 4; i++)
		if (parts[i])
			printf("%s%s", n++ ? " " : "", parts[i]);
	putchar('\n');
	return 0;
}
