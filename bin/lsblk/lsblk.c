/* lsblk: list the block devices (blk/... in the name service). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>

static int cmp(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

int main(void)
{
	char *names[256];
	char buf[64];
	int n = 0;

	for (int i = 0; n < 256 && ns_list(i, buf, sizeof(buf)) == 0; i++)
		if (strncmp(buf, "blk/", 4) == 0)
			names[n++] = strdup(buf);
	qsort(names, n, sizeof(names[0]), cmp);

	printf("%-10s %10s %6s  %s\n", "NAME", "SIZE(MiB)", "SECTOR", "DESCRIPTION");
	for (int i = 0; i < n; i++) {
		int h = ns_lookup(names[i], false);
		if (h < 0)
			continue;
		char desc[65];
		struct ipc_msg m = { .tag = BLK_INFO, .rbuf = desc, .rmax = sizeof(desc) - 1 };
		if (ipc_call(h, &m) == 0 && m.w[0] == 0) {
			desc[m.rlen] = '\0';
			printf("%-10s %10llu %6llu  %s\n", names[i] + 4,
			       (unsigned long long)(m.w[1] * m.w[2] >> 20),
			       (unsigned long long)m.w[2], desc);
		}
		sys_handle_close(h);
	}
	return 0;
}
