/*
 * find: walk directory trees.
 *
 *   find [path ...] [-maxdepth n] [-name pattern] [-type f|d|l|c|b]
 *
 * Prints each file under the paths (".": the default) that passes all
 * the tests: -name matches the last component against a shell pattern,
 * -type the kind of file.  -maxdepth stops descending n levels below
 * the paths.  Symbolic links are not followed.
 */
#include <dirent.h>
#include <err.h>
#include <fnmatch.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static const char *name_pattern;
static int type;                /* S_IF*, 0: any */
static int maxdepth = INT_MAX;
static int status;

static bool passes(const char *path, const struct stat *st)
{
	if (type && (st->st_mode & S_IFMT) != (mode_t)type)
		return false;
	if (name_pattern) {
		const char *base = strrchr(path, '/');
		base = base && base[1] ? base + 1 : path;
		if (fnmatch(name_pattern, base, 0) != 0)
			return false;
	}
	return true;
}

static void walk(const char *path, int depth)
{
	struct stat st;

	if (lstat(path, &st) < 0) {
		warn("%s", path);
		status = 1;
		return;
	}
	if (passes(path, &st))
		puts(path);
	if (!S_ISDIR(st.st_mode) || depth >= maxdepth)
		return;
	DIR *d = opendir(path);
	if (!d) {
		warn("%s", path);
		status = 1;
		return;
	}
	struct dirent *e;
	while ((e = readdir(d))) {
		if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
			continue;
		char sub[PATH_MAX];
		size_t len = strlen(path);
		const char *sep = len && path[len - 1] == '/' ? "" : "/";
		if (snprintf(sub, sizeof(sub), "%s%s%s", path, sep, e->d_name) >= (int)sizeof(sub)) {
			warnx("%s%s%s: name too long", path, sep, e->d_name);
			status = 1;
			continue;
		}
		walk(sub, depth + 1);
	}
	closedir(d);
}

static int file_type(const char *s)
{
	if (s[0] && s[1] == '\0') {
		switch (s[0]) {
		case 'f': return S_IFREG;
		case 'd': return S_IFDIR;
		case 'l': return S_IFLNK;
		case 'c': return S_IFCHR;
		case 'b': return S_IFBLK;
		}
	}
	return 0;
}

int main(int argc, char **argv)
{
	int first = 1, npaths = 0;

	while (first + npaths < argc && argv[first + npaths][0] != '-')
		npaths++;
	for (int i = first + npaths; i < argc; i += 2) {
		const char *arg = i + 1 < argc ? argv[i + 1] : NULL;
		if (!arg)
			goto usage;
		if (strcmp(argv[i], "-name") == 0)
			name_pattern = arg;
		else if (strcmp(argv[i], "-type") == 0 && (type = file_type(arg)))
			;
		else if (strcmp(argv[i], "-maxdepth") == 0 && arg[0] >= '0' && arg[0] <= '9')
			maxdepth = atoi(arg);
		else
			goto usage;
	}
	if (npaths == 0)
		walk(".", 0);
	for (int i = 0; i < npaths; i++)
		walk(argv[first + i], 0);
	return status;
usage:
	fprintf(stderr, "usage: find [path ...] [-maxdepth n] [-name pattern] [-type f|d|l|c|b]\n");
	return 2;
}
