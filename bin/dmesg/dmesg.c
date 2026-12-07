/* dmesg: print the kernel message buffer. */
#include <stdio.h>
#include <unistd.h>
#include <inix/sys.h>

int main(void)
{
	static char buf[65536];
	long n = sys_klog_read(buf, sizeof(buf));
	if (n < 0) {
		fprintf(stderr, "dmesg: cannot read the kernel log\n");
		return 1;
	}
	write(1, buf, n);
	return 0;
}
