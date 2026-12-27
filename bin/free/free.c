/* free: memory usage. */
#include <stdio.h>
#include <inix/sys.h>

int main(void)
{
	struct sys_sysinfo si;
	sys_sysinfo(&si);
	unsigned long total = si.mem_total >> 10, free_kb = si.mem_free >> 10;
	unsigned long cache = si.mem_cached_kib;
	/* The caches are given back when memory runs out: available, as good as free. */
	printf("%10s %10s %10s %10s %10s\n", "total", "used", "free", "cache", "available");
	printf("Mem: %10lu %10lu %10lu %10lu %10lu  KiB\n", total, total - free_kb - cache, free_kb,
	       cache, free_kb + cache);
	return 0;
}
