/*
 * lsblk: list the block devices (blk/... in the name service); with -f,
 * the file systems on them instead.
 */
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

int main(int argc, char **argv)
{
	bool files = argc == 2 && strcmp(argv[1], "-f") == 0;
	char *names[256];
	char buf[64];
	int n = 0;

	if (argc > 1 && !files) {
		fprintf(stderr, "usage: lsblk [-f]\n");
		return 2;
	}
	for (int i = 0; n < 256 && ns_list(i, buf, sizeof(buf)) == 0; i++)
		if (strncmp(buf, "blk/", 4) == 0)
			names[n++] = strdup(buf);
	qsort(names, n, sizeof(names[0]), cmp);

	if (files) {
		printf("%-10s %-8s %-16s %s\n", "NAME", "TYPE", "LABEL", "UUID");
		for (int i = 0; i < n; i++) {
			struct blk_fs fs;
			if (blk_probe(names[i], &fs) == 0)
				printf("%-10s %-8s %-16s %s%s\n", names[i] + 4, fs.type,
				       fs.label[0] ? fs.label : "-", fs.uuid[0] ? fs.uuid : "-",
				       fs.errors ? "  (errors noted)" : "");
		}
		return 0;
	}
	printf("%-10s %10s %6s  %s\n", "NAME", "SIZE(MiB)", "SECTOR", "DESCRIPTION");
	for (int i = 0; i < n; i++) {
		int h = ns_lookup(names[i], false);
		if (h < 0)
			continue;
		char desc[65];
		struct ipc_msg m = { .tag = BLK_INFO };
		if (ipc_rpc_str(h, &m, desc, sizeof(desc)) == 0) {
			printf("%-10s %10llu %6llu  %s\n", names[i] + 4,
			       (unsigned long long)(m.w[1] * m.w[2] >> 20),
			       (unsigned long long)m.w[2], desc);
		}
		sys_handle_close(h);
	}
	return 0;
}
