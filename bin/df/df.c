/*
 * df: show free space on file systems.
 *
 *   df [-h] [file ...]
 *
 * Every mount, or those holding the files named, with sizes in KiB, or
 * in K, M and G with -h.  A bind mount shows its file system's space.
 */
#include <err.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/statvfs.h>
#include <inix/server.h>

#define MAX_MOUNTS 64

static struct {
	char path[PATH_MAX], what[64];
} mounts[MAX_MOUNTS];
static int nmounts;
static bool human;

static void size(uint64_t bytes)
{
	if (!human) {
		printf(" %10llu", (unsigned long long)(bytes / 1024));
		return;
	}
	/* One decimal below 10: 1.5M, 12M. */
	const char *units = "KMGT";
	uint64_t unit = 1024;
	int u = 0;
	while (bytes / unit >= 1024 && u < 3) {
		unit *= 1024;
		u++;
	}
	uint64_t tenths = (bytes * 10 + unit / 2) / unit;
	if (bytes == 0)
		printf(" %6s", "0");
	else if (tenths < 100)
		printf(" %3llu.%llu%c", (unsigned long long)(tenths / 10),
		       (unsigned long long)(tenths % 10), units[u]);
	else
		printf(" %5llu%c", (unsigned long long)((tenths + 5) / 10), units[u]);
}

static int show(int i)
{
	struct statvfs sv;
	if (statvfs(mounts[i].path, &sv) < 0) {
		warn("%s", mounts[i].path);
		return 1;
	}
	uint64_t total = sv.f_blocks * sv.f_frsize, used = (sv.f_blocks - sv.f_bfree) * sv.f_frsize;
	uint64_t avail = sv.f_bavail * sv.f_frsize;
	printf("%-20s", mounts[i].what);
	size(total);
	size(used);
	size(avail);
	/* Of what users may have: used + avail (root's reserve left out). */
	if (used + avail)
		printf(" %3llu%%", (unsigned long long)((used * 100 + used + avail - 1) / (used + avail)));
	else
		printf("    -");
	printf(" %s%s\n", mounts[i].path, sv.f_flag & ST_RDONLY ? " (read-only)" : "");
	return 0;
}

/* The mount holding path: the longest mount point that is a prefix of it. */
static int holding(const char *path)
{
	char abs[PATH_MAX], cwd[PATH_MAX];
	int best = -1;

	if (path[0] == '/')
		strlcpy(abs, path, sizeof(abs));
	else if (!getcwd(cwd, sizeof(cwd)) ||
		 snprintf(abs, sizeof(abs), "%s/%s", cwd, path) >= (int)sizeof(abs))
		return -1;
	for (int i = 0; i < nmounts; i++) {
		size_t n = strlen(mounts[i].path);
		bool below = n == 1 || (strncmp(abs, mounts[i].path, n) == 0 &&
					(abs[n] == '/' || abs[n] == '\0'));
		if (below && (best < 0 || n > strlen(mounts[best].path)))
			best = i;
	}
	return best;
}

int main(int argc, char **argv)
{
	int i = 1, status = 0;

	if (i < argc && strcmp(argv[i], "-h") == 0) {
		human = true;
		i++;
	}
	if (i < argc && argv[i][0] == '-') {
		fprintf(stderr, "usage: df [-h] [file ...]\n");
		return 2;
	}
	while (nmounts < MAX_MOUNTS &&
	       vfs_getmount(nmounts, mounts[nmounts].path, PATH_MAX, mounts[nmounts].what,
			sizeof(mounts[0].what)) == 0)
		nmounts++;
	printf("%-20s %*s %*s %*s Use%% Mounted on\n", "File system", human ? 6 : 10,
	       human ? "Size" : "KiB", human ? 6 : 10, "Used", human ? 6 : 10, "Avail");
	if (i == argc) {
		for (int m = 0; m < nmounts; m++)
			status |= show(m);
		return status;
	}
	for (; i < argc; i++) {
		int m = holding(argv[i]);
		if (m < 0 || access(argv[i], F_OK) < 0) {
			warn("%s", argv[i]);
			status = 1;
			continue;
		}
		status |= show(m);
	}
	return status;
}
