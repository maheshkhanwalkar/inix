/*
 * install: copy files into place, with a mode and owner.
 *
 *   install [-cps] [-m mode] [-o owner] [-g group] file target
 *   install [-cps] [-m mode] [-o owner] [-g group] file ... dir
 *   install -d [-m mode] [-o owner] [-g group] dir ...
 *
 * As BSD's: a file is copied (written beside the target and renamed
 * over it, so a running program is not changed under it), with mode
 * 0755 unless -m says; -d makes directories, their parents too.  -c is
 * the default (and there for old makefiles), -p keeps the times, and -s,
 * which strips programs, does nothing here: ports strip their own.
 */
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static mode_t mode = 0755;
static uid_t uid = (uid_t)-1;
static gid_t gid = (gid_t)-1;
static bool keep_times;

static void usage(void)
{
	fprintf(stderr, "usage: install [-cps] [-m mode] [-o owner] [-g group] file ... target\n"
			"       install -d [-m mode] [-o owner] [-g group] dir ...\n");
	exit(2);
}

/* An octal mode, or a symbolic one as chmod has them, from 0. */
static mode_t parse_mode(const char *s)
{
	char *e;
	long m = strtol(s, &e, 8);
	if (*s && !*e && m >= 0 && m <= 07777)
		return m;
	/* [ugoa]*[+-=][rwxst]*, comma separated */
	mode_t r = 0;
	for (const char *p = s; *p;) {
		mode_t who = 0, bits = 0;
		for (; strchr("ugoa", *p) && *p; p++)
			who |= *p == 'u' ? 04700 : *p == 'g' ? 02070 : *p == 'o' ? 00007 : 07777;
		if (!who)
			who = 07777;
		char op = *p++;
		if (op != '+' && op != '-' && op != '=')
			errx(2, "%s: not a mode", s);
		for (; *p && *p != ','; p++) {
			if (!strchr("rwxst", *p))
				errx(2, "%s: not a mode", s);
			bits |= *p == 'r' ? 0444 : *p == 'w' ? 0222 : *p == 'x' ? 0111 :
				*p == 's' ? 06000 : 01000;
		}
		bits &= who;
		if (op == '=')
			r = (r & ~who) | bits;
		else if (op == '+')
			r |= bits;
		else
			r &= ~bits;
		if (*p == ',')
			p++;
	}
	return r;
}

static void set_owner(const char *path)
{
	if ((uid != (uid_t)-1 || gid != (gid_t)-1) && chown(path, uid, gid) < 0)
		err(1, "%s", path);
}

/*
 * After mkdir fails: is the directory there anyway?  (Not only EEXIST:
 * a mount point says EBUSY.)
 */
static bool exists_as_dir(const char *path)
{
	struct stat st;
	int e = errno;
	bool dir = stat(path, &st) == 0 && S_ISDIR(st.st_mode);

	errno = e;
	return dir;
}

/* mkdir -p, the last with mode and owner. */
static void make_dir(const char *path)
{
	char *p = strdup(path);
	if (!p)
		err(1, NULL);
	for (char *s = p + 1; ; s++) {
		s = strchr(s, '/');
		if (s)
			*s = '\0';
		if (mkdir(p, s ? 0755 : mode) < 0 && !exists_as_dir(p))
			err(1, "%s", p);
		if (!s)
			break;
		*s = '/';
		while (s[1] == '/')
			s++;
	}
	free(p);
	if (chmod(path, mode) < 0)
		err(1, "%s", path);
	set_owner(path);
}

static void copy(const char *from, const char *to)
{
	struct stat st;
	int in = open(from, O_RDONLY);
	if (in < 0 || fstat(in, &st) < 0)
		err(1, "%s", from);
	if (S_ISDIR(st.st_mode))
		errx(1, "%s: a directory", from);

	char tmp[4096];
	snprintf(tmp, sizeof(tmp), "%s.inst%d", to, (int)getpid());
	int out = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (out < 0)
		err(1, "%s", to);
	static char buf[65536];
	ssize_t n;
	while ((n = read(in, buf, sizeof(buf))) > 0)
		if (write(out, buf, n) != n)
			goto fail;
	if (n < 0 || fchmod(out, mode) < 0)
		goto fail;
	if (keep_times) {
		struct timespec ts[2] = { st.st_atim, st.st_mtim };
		futimens(out, ts);
	}
	close(in);
	if (close(out) < 0)
		goto fail;
	set_owner(tmp);
	if (rename(tmp, to) < 0)
		goto fail;
	return;
fail:
	warn("%s", to);
	unlink(tmp);
	exit(1);
}

int main(int argc, char **argv)
{
	int c;
	bool dirs = false;
	while ((c = getopt(argc, argv, "cdpsm:o:g:")) != -1) {
		switch (c) {
		case 'c': case 's': break;
		case 'd': dirs = true; break;
		case 'p': keep_times = true; break;
		case 'm': mode = parse_mode(optarg); break;
		case 'o': {
			struct passwd *pw = getpwnam(optarg);
			char *e;
			uid = pw ? pw->pw_uid : (uid_t)strtoul(optarg, &e, 10);
			if (!pw && *e)
				errx(1, "%s: no such user", optarg);
			break;
		}
		case 'g': {
			struct group *gr = getgrnam(optarg);
			char *e;
			gid = gr ? gr->gr_gid : (gid_t)strtoul(optarg, &e, 10);
			if (!gr && *e)
				errx(1, "%s: no such group", optarg);
			break;
		}
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;

	if (dirs) {
		if (argc < 1)
			usage();
		for (int i = 0; i < argc; i++)
			make_dir(argv[i]);
		return 0;
	}
	if (argc < 2)
		usage();
	const char *target = argv[argc - 1];
	struct stat st;
	bool to_dir = stat(target, &st) == 0 && S_ISDIR(st.st_mode);
	if (argc > 2 && !to_dir)
		errx(1, "%s: not a directory", target);
	for (int i = 0; i < argc - 1; i++) {
		if (!to_dir) {
			copy(argv[i], target);
			continue;
		}
		const char *base = strrchr(argv[i], '/');
		char path[4096];
		snprintf(path, sizeof(path), "%s/%s", target, base ? base + 1 : argv[i]);
		copy(argv[i], path);
	}
	return 0;
}
