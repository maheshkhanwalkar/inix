/*
 * lsblk: list the block devices (blk/... in the name service); with -f,
 * the file systems on them instead.
 */
#include <stdbool.h>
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
		/*
		 * The boot disk's names (boot, bootp1, ...) are another name
		 * for a disk listed too: said so, by the file system's id.
		 */
		static struct blk_fs fs[256];
		bool found[256];
		for (int i = 0; i < n; i++)
			found[i] = blk_probe(names[i], &fs[i]) == 0;
		printf("%-10s %-8s %-16s %s\n", "NAME", "TYPE", "LABEL", "UUID");
		for (int i = 0; i < n; i++) {
			if (!found[i])
				continue;
			const char *same = NULL;
			for (int j = 0; j < n && !same && strncmp(names[i], "blk/boot", 8) == 0; j++)
				if (found[j] && j != i && strncmp(names[j], "blk/boot", 8) != 0 &&
				    fs[j].uuid[0] && strcmp(fs[j].uuid, fs[i].uuid) == 0 &&
				    strcmp(fs[j].type, fs[i].type) == 0)
					same = names[j] + 4;
			printf("%-10s %-8s %-16s %s", names[i] + 4, fs[i].type,
			       fs[i].label[0] ? fs[i].label : "-", fs[i].uuid[0] ? fs[i].uuid : "-");
			if (fs[i].errors)
				printf("  (errors noted)");
			if (same)
				printf("  (%s)", same);
			printf("\n");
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
