/*
 * cp: copy files.
 *
 *   cp [-prv] source target
 *   cp [-prv] source ... directory
 *
 * A copy gets the source's mode (less the umask, unless -p).  -r:
 * directories too, with all in them; symbolic links in them are copied
 * as links.  -p: the owner (if we may), mode and times as well.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

static bool recursive, preserve, verbose;

static int fail(const char *path)
{
	fprintf(stderr, "cp: %s: %s\n", path, strerror(errno));
	return 1;
}

/* -p: what the copy keeps of the source. */
static void keep_attributes(const char *dst, const struct stat *st, bool link)
{
	if (!preserve)
		return;
	struct timespec times[2] = { st->st_atim, st->st_mtim };
	utimensat(AT_FDCWD, dst, times, link ? AT_SYMLINK_NOFOLLOW : 0);
	lchown(dst, st->st_uid, st->st_gid);    /* (only root may give files away) */
	if (!link)
		chmod(dst, st->st_mode & 07777);
}

static int copy_file(const char *src, const char *dst, const struct stat *st)
{
	static char buf[65536];
	int in = open(src, O_RDONLY), out = -1, status = 1;
	ssize_t n;

	if (in < 0)
		return fail(src);
	out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, st->st_mode & 0777);
	if (out < 0) {
		fail(dst);
		goto out;
	}
	while ((n = read(in, buf, sizeof(buf))) > 0) {
		for (ssize_t done = 0; done < n;) {
			ssize_t w = write(out, buf + done, n - done);
			if (w < 0) {
				fail(dst);
				goto out;
			}
			done += w;
		}
	}
	if (n < 0) {
		fail(src);
		goto out;
	}
	status = 0;
out:
	close(in);
	if (out >= 0 && close(out) < 0 && status == 0)
		status = fail(dst);
	if (status == 0)
		keep_attributes(dst, st, false);
	return status;
}

static int copy(const char *src, const char *dst, bool top);

static int copy_dir(const char *src, const char *dst, const struct stat *st)
{
	if (mkdir(dst, (st->st_mode & 0777) | 0700) < 0 && errno != EEXIST)
		return fail(dst);
	DIR *d = opendir(src);
	if (!d)
		return fail(src);
	int status = 0;
	struct dirent *e;
	while ((e = readdir(d))) {
		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
			continue;
		char s[PATH_MAX], t[PATH_MAX];
		if (snprintf(s, sizeof(s), "%s/%s", src, e->d_name) >= (int)sizeof(s) ||
		    snprintf(t, sizeof(t), "%s/%s", dst, e->d_name) >= (int)sizeof(t)) {
			errno = ENAMETOOLONG;
			status |= fail(s);
			continue;
		}
		status |= copy(s, t, false);
	}
	closedir(d);
	keep_attributes(dst, st, false);
	return status;
}

/* Copy src to dst; a link on the command line is followed, one inside a tree not. */
static int copy(const char *src, const char *dst, bool top)
{
	struct stat st;
	if ((top ? stat(src, &st) : lstat(src, &st)) < 0)
		return fail(src);
	if (verbose)
		printf("%s -> %s\n", src, dst);
	if (S_ISDIR(st.st_mode)) {
		if (!recursive) {
			fprintf(stderr, "cp: %s: is a directory (cp -r)\n", src);
			return 1;
		}
		return copy_dir(src, dst, &st);
	}
	if (S_ISLNK(st.st_mode)) {
		char target[PATH_MAX];
		ssize_t n = readlink(src, target, sizeof(target) - 1);
		if (n < 0)
			return fail(src);
		target[n] = '\0';
		unlink(dst);
		if (symlink(target, dst) < 0)
			return fail(dst);
		keep_attributes(dst, &st, true);
		return 0;
	}
	return copy_file(src, dst, &st);
}

int main(int argc, char **argv)
{
	int c;

	while ((c = getopt(argc, argv, "prRv")) != -1) {
		switch (c) {
		case 'p': preserve = true; break;
		case 'r': case 'R': recursive = true; break;
		case 'v': verbose = true; break;
		default: goto usage;
		}
	}
	argc -= optind;
	argv += optind;
	if (argc < 2)
		goto usage;

	struct stat st;
	const char *dst = argv[argc - 1];
	bool to_dir = stat(dst, &st) == 0 && S_ISDIR(st.st_mode);
	if (argc > 2 && !to_dir) {
		fprintf(stderr, "cp: %s: not a directory\n", dst);
		return 1;
	}
	int status = 0;
	for (int i = 0; i < argc - 1; i++) {
		char path[PATH_MAX];
		if (to_dir) {
			/* (Its last name: "a/b/" is b.) */
			char src[PATH_MAX];
			snprintf(src, sizeof(src), "%s", argv[i]);
			size_t len = strlen(src);
			while (len > 1 && src[len - 1] == '/')
				src[--len] = '\0';
			const char *base = strrchr(src, '/');
			snprintf(path, sizeof(path), "%s/%s", dst, base ? base + 1 : src);
		} else {
			snprintf(path, sizeof(path), "%s", dst);
		}
		status |= copy(argv[i], path, true);
	}
	return status;
usage:
	fprintf(stderr, "usage: cp [-prv] source target | cp [-prv] source ... directory\n");
	return 2;
}
