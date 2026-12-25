/*
 * du: the disk space files take.
 *
 *   du [-a | -s] [-chkx] [-d depth] [file ...]
 *
 * For each directory (and with -a each file) under the files (. if
 * none), the space it takes with all below it, in KiB (-h: K, M, G).
 * -s: only the totals of the files named; -c: a grand total too;
 * -d: directories no deeper than depth; -x: stay on one file system.
 * A file with several links counts once.
 */
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

static bool all, summary, human, one_fs;
static long max_depth = -1;
static int status;
static dev_t top_dev;

/* Files with several links seen so far (dev, ino), counted once. */
static struct seen {
	dev_t dev;
	ino_t ino;
} *seen;
static size_t nseen, seen_cap;

static bool seen_before(const struct stat *st)
{
	for (size_t i = 0; i < nseen; i++)
		if (seen[i].dev == st->st_dev && seen[i].ino == st->st_ino)
			return true;
	if (nseen == seen_cap) {
		seen_cap = seen_cap ? 2 * seen_cap : 64;
		seen = realloc(seen, seen_cap * sizeof(*seen));
	}
	seen[nseen].dev = st->st_dev;
	seen[nseen++].ino = st->st_ino;
	return false;
}

static void show(long long blocks, const char *path)
{
	long long kib = (blocks + 1) / 2;       /* (512-byte blocks) */
	if (!human) {
		printf("%lld\t%s\n", kib, path);
		return;
	}
	double v = kib;
	const char *units = "KMGT";
	int u = 0;
	while (v >= 1024 && u < 3) {
		v /= 1024;
		u++;
	}
	if (v < 10 && u)
		printf("%.1f%c\t%s\n", v, units[u], path);
	else
		printf("%.0f%c\t%s\n", v, units[u], path);
}

static long long du(const char *path, long depth, bool top)
{
	struct stat st;
	if (lstat(path, &st) < 0) {
		fprintf(stderr, "du: %s: %s\n", path, strerror(errno));
		status = 1;
		return 0;
	}
	if (top)
		top_dev = st.st_dev;
	if (one_fs && st.st_dev != top_dev)
		return 0;
	if (st.st_nlink > 1 && !S_ISDIR(st.st_mode) && seen_before(&st))
		return 0;
	long long total = st.st_blocks;
	if (!S_ISDIR(st.st_mode)) {
		if ((all && !summary) || top)
			if (max_depth < 0 || depth <= max_depth)
				show(total, path);
		return total;
	}
	DIR *d = opendir(path);
	if (!d) {
		fprintf(stderr, "du: %s: %s\n", path, strerror(errno));
		status = 1;
	} else {
		struct dirent *e;
		while ((e = readdir(d))) {
			if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
				continue;
			char sub[PATH_MAX];
			snprintf(sub, sizeof(sub), "%s%s%s", path,
				 path[strlen(path) - 1] == '/' ? "" : "/", e->d_name);
			total += du(sub, depth + 1, false);
		}
		closedir(d);
	}
	if ((!summary || top) && (max_depth < 0 || depth <= max_depth))
		show(total, path);
	return total;
}

int main(int argc, char **argv)
{
	int c;
	bool grand = false;

	while ((c = getopt(argc, argv, "aschkxd:")) != -1) {
		switch (c) {
		case 'a': all = true; break;
		case 's': summary = true; break;
		case 'c': grand = true; break;
		case 'h': human = true; break;
		case 'k': human = false; break;
		case 'x': one_fs = true; break;
		case 'd': max_depth = atol(optarg); break;
		default:
			fprintf(stderr, "usage: du [-a | -s] [-chkx] [-d depth] [file ...]\n");
			return 2;
		}
	}
	long long total = 0;
	if (optind == argc)
		total = du(".", 0, true);
	for (int i = optind; i < argc; i++)
		total += du(argv[i], 0, true);
	if (grand)
		show(total, "total");
	return status;
}
