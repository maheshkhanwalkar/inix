/* free: memory usage. */
#include <stdio.h>
#include <inix/sys.h>

int main(void)
{
	struct sys_sysinfo si;
	sys_sysinfo(&si);
	unsigned long total = si.mem_total >> 10, free_kb = si.mem_free >> 10;
	printf("%10s %10s %10s\n", "total", "used", "free");
	printf("Mem: %10lu %10lu %10lu  KiB\n", total, total - free_kb, free_kb);
	return 0;
}
