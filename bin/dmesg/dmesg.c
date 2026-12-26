/* dmesg: print the kernel message buffer. */
#include <err.h>
#include <stdio.h>
#include <unistd.h>
#include <inix/sys.h>

int main(void)
{
	static char buf[65536];
	long n = sys_klog_read(buf, sizeof(buf), NULL);
	if (n < 0)
		errx(1, "cannot read the kernel log");
	write(1, buf, n);
	return 0;
}
