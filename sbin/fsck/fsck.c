/*
 * fsck: check file systems, with the checker for each one's type.
 *
 *   fsck [-n | -p | -y] [-fv] [dir | device ...]
 *
 * Without operands, the file systems /etc/fstab lists with a pass
 * number, pass 1 before pass 2 and so on (the root's is 1); with -p,
 * as at boot, those mounted already are left out (the root: init
 * checked it).  An operand is a mount point or device in /etc/fstab, or
 * else a device (blk/sd0p1, LABEL=name, UUID=id), whose superblock
 * says its type.  The checker is /sbin/fsck.ext2 for ext2fs and
 * /sbin/fsck.fat for msdosfs, given the flags and the device.
 *
 * Exits with the checkers' statuses or'ed together: 0 if every file
 * system is clean, 1 if one was repaired, 4 if errors are left on one,
 * 8 if one could not be checked.
 */
#include <err.h>
#include <fstab.h>
#include <limits.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <inix/server.h>

#define MAX_FS 64

struct check {
	char *spec, *type;              /* (type: NULL to probe for it) */
	int pass;
	bool nofail;
};

static char *flags[4];
static int nflags;
static bool preen;

/* The checker for a type, or NULL. */
static const char *checker(const char *type)
{
	if (strcmp(type, "ext2fs") == 0)
		return "/sbin/fsck.ext2";
	if (strcmp(type, "msdosfs") == 0)
		return "/sbin/fsck.fat";
	return NULL;
}

static bool has_opt(const char *opts, const char *opt)
{
	size_t n = strlen(opt);
	for (const char *p = opts; p; p = strchr(p, ',')) {
		if (*p == ',')
			p++;
		if (strncmp(p, opt, n) == 0 && (p[n] == ',' || p[n] == '\0'))
			return true;
	}
	return false;
}

static bool mounted(const char *dir)
{
	char path[PATH_MAX], what[128];
	for (int i = 0; vfs_getmount(i, path, sizeof(path), what, sizeof(what)) == 0; i++)
		if (strcmp(path, dir) == 0)
			return true;
	return false;
}

/* Check one file system; the checker's status. */
static int check(const struct check *c)
{
	char dev[64], path[80];
	struct blk_fs fs;

	if (blk_find(c->spec, dev, sizeof(dev)) < 0) {
		if (c->nofail)
			return 0;
		warnx("%s: no such device", c->spec);
		return 8;
	}
	const char *type = c->type;
	if (!type || strcmp(type, "auto") == 0) {
		if (blk_probe(dev, &fs) < 0) {
			warnx("%s: no file system it knows", dev);
			return 8;
		}
		type = fs.type;
	}
	const char *prog = checker(type);
	if (!prog) {
		warnx("%s: no checker for %s", dev, type);
		return 8;
	}
	snprintf(path, sizeof(path), "/srv/%s", dev);
	char *argv[8] = { strrchr(prog, '/') + 1 };
	int n = 1;
	for (int i = 0; i < nflags; i++)
		argv[n++] = flags[i];
	argv[n++] = path;
	argv[n] = NULL;

	extern char **environ;
	pid_t pid;
	int status, r = posix_spawn(&pid, prog, NULL, NULL, argv, environ);
	if (r != 0) {
		warnx("%s: %s", prog, strerror(r));
		return 8;
	}
	if (waitpid(pid, &status, 0) < 0 || !WIFEXITED(status))
		return 8;
	return WEXITSTATUS(status);
}

static int by_pass(const void *a, const void *b)
{
	const struct check *x = a, *y = b;
	return x->pass - y->pass;
}

/* The file systems /etc/fstab gives a pass, in pass order. */
static int from_fstab(struct check *list)
{
	struct fstab *e;
	int n = 0;

	if (!setfsent())
		err(8, "%s", _PATH_FSTAB);
	while ((e = getfsent()) && n < MAX_FS) {
		if (e->fs_passno <= 0 || !checker(e->fs_vfstype) || (preen && mounted(e->fs_file)))
			continue;
		list[n++] = (struct check){ strdup(e->fs_spec), strdup(e->fs_vfstype),
					    e->fs_passno, has_opt(e->fs_mntops, "nofail") };
	}
	endfsent();
	/* (qsort is not stable: lines of a pass keep their order by index.) */
	for (int i = 0; i < n; i++)
		list[i].pass = list[i].pass * MAX_FS + i;
	qsort(list, n, sizeof(list[0]), by_pass);
	return n;
}

static int usage(void)
{
	fprintf(stderr, "usage: fsck [-n | -p | -y] [-fv] [dir | device ...]\n");
	return 8;
}

int main(int argc, char **argv)
{
	static struct check list[MAX_FS];
	int c, n = 0, status = 0;

	while ((c = getopt(argc, argv, "npyfv")) != -1) {
		switch (c) {
		case 'n': case 'p': case 'y': case 'f': case 'v':
			if (nflags == (int)(sizeof(flags) / sizeof(flags[0])))
				return usage();
			flags[nflags++] = c == 'n' ? "-n" : c == 'p' ? "-p" : c == 'y' ? "-y" :
					  c == 'f' ? "-f" : "-v";
			preen |= c == 'p';
			break;
		default:
			return usage();
		}
	}
	if (optind == argc) {
		n = from_fstab(list);
	} else {
		for (; optind < argc && n < MAX_FS; optind++) {
			struct fstab *e = getfsfile(argv[optind]);
			if (!e)
				e = getfsspec(argv[optind]);
			list[n].spec = e ? strdup(e->fs_spec) : argv[optind];
			list[n++].type = e ? strdup(e->fs_vfstype) : NULL;
		}
		endfsent();
	}
	for (int i = 0; i < n; i++)
		status |= check(&list[i]);
	return status;
}
