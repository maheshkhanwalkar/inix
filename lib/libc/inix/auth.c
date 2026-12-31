/* Clients of the authentication server (see <inix/auth.h>). */
#include <ctype.h>
#include <errno.h>
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <inix/auth.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/spawn.h>
#include <inix/sys.h>
#include "libc.h"

#define MAX_FIELD 256

#define SUDO_MAX (16 * 1024)    /* authd's buffer */

static int auth_cache;                  /* (ns_service's) */

/* The authentication server's handle, or -errno. */
static int server(void)
{
	return ns_service(&auth_cache, "auth", false);
}

/*
 * A call to h failed with r: true if that was because authd had died,
 * and it is back, so the call can be made again.
 */
static bool again(long r, int h)
{
	return r == -EPIPE && ns_service_lost(&auth_cache, h, "auth");
}

/*
 * Send up to three strings, '\0'-separated (up to the first NULL); a
 * handle in the answer goes in *h if h, else is closed.
 */
static long call(uint32_t label, const char *a, const char *b, const char *c, int *h)
{
	char buf[3 * MAX_FIELD];
	const char *fields[] = { a, b, c };
	size_t len = 0;

	for (int i = 0; i < 3 && fields[i]; i++) {
		size_t n = strlen(fields[i]);
		if (n >= MAX_FIELD)
			return -ENAMETOOLONG;
		memcpy(buf + len, fields[i], n + 1);
		len += n + 1;
	}
	struct ipc_msg m;
	long r;
	for (int tries = 0; tries < 2; tries++) {
		int h = server();
		if (h < 0) {
			r = h;
			break;
		}
		m = (struct ipc_msg){ .tag = label, .sbuf = buf, .slen = len };
		if (!again(r = ipc_rpc(h, &m), h))
			break;
	}
	explicit_bzero(buf, sizeof(buf));
	if (r >= 0 && (m.tag & IPC_TAG_HANDLE)) {
		if (h)
			*h = m.w[3];
		else
			sys_handle_close(m.w[3]);
	}
	return r;
}

/* We are someone else now, in the namespace authd gave us to go with it. */
int auth_become(const char *user, const char *password)
{
	int ns = 0;
	long r = call(AUTH_BECOME, user, password, NULL, &ns);
	if (r >= 0 && ns > 0)
		ns_set(ns);
	return __seterr(r);
}

/* ------------------------------------------------------------ limits */

/* /etc/limits' resources: name, resource and unit (as ulimit's). */
static const struct {
	const char *name;
	int res;
	unsigned unit;
} resources[] = {
	{ "cpu", RLIMIT_CPU, 1 },       { "fsize", RLIMIT_FSIZE, 1024 },
	{ "data", RLIMIT_DATA, 1024 },  { "stack", RLIMIT_STACK, 1024 },
	{ "core", RLIMIT_CORE, 1024 },  { "nofile", RLIMIT_NOFILE, 1 },
	{ "nproc", RLIMIT_NPROC, 1 },   { "as", RLIMIT_AS, 1024 },
};
#define NRES (sizeof(resources) / sizeof(resources[0]))

/* Is 'who' (a user, %group or *) us, pw? */
static bool limits_match(const char *who, const struct passwd *pw)
{
	if (strcmp(who, "*") == 0)
		return true;
	if (who[0] != '%')
		return strcmp(who, pw->pw_name) == 0;
	struct group *gr = getgrnam(who + 1);
	if (!gr)
		return false;
	if (gr->gr_gid == getgid())
		return true;
	gid_t groups[NGROUPS_MAX];
	int n = getgroups(NGROUPS_MAX, groups);
	for (int i = 0; i < n; i++)
		if (groups[i] == gr->gr_gid)
			return true;
	return false;
}

/* A limit: a number (times unit), unlimited, or - (keep: *keep). */
static bool limits_value(const char *s, unsigned unit, rlim_t *v, bool *keep)
{
	char *end;
	*keep = strcmp(s, "-") == 0;
	if (*keep)
		return true;
	if (strcmp(s, "unlimited") == 0) {
		*v = RLIM_INFINITY;
		return true;
	}
	if (!isdigit((unsigned char)*s))
		return false;
	unsigned long long n = strtoull(s, &end, 10);
	*v = n * unit;
	return !*end && n <= RLIM_INFINITY / unit;
}

/*
 * Apply /etc/limits (see the file) for pw: the last line for each
 * resource that matches.  Lines that make no sense are reported, and
 * skipped; a limit that cannot be had (a hard one raised) is left.
 */
static void apply_limits(const struct passwd *pw)
{
	FILE *f = fopen("/etc/limits", "r");
	struct want {
		bool set, keep_cur, keep_max;
		rlim_t cur, max;
	} want[NRES] = { 0 };
	char line[256], who[64], name[16], soft[32], hard[32];
	int lineno = 0;

	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		lineno++;
		line[strcspn(line, "#\n")] = '\0';
		int n = sscanf(line, "%63s %15s %31s %31s", who, name, soft, hard);
		if (n <= 0)
			continue;
		size_t r;
		for (r = 0; r < NRES && strcmp(resources[r].name, name) != 0; r++)
			;
		bool kc, km;
		rlim_t cur, max;
		if (n != 4 || r == NRES || !limits_value(soft, resources[r].unit, &cur, &kc) ||
		    !limits_value(hard, resources[r].unit, &max, &km)) {
			fprintf(stderr, "/etc/limits:%d: not a limit\n", lineno);
			continue;
		}
		if (limits_match(who, pw))
			want[r] = (struct want){ true, kc, km, cur, max };
	}
	fclose(f);

	for (size_t r = 0; r < NRES; r++) {
		struct rlimit rl;
		if (!want[r].set || getrlimit(resources[r].res, &rl) < 0)
			continue;
		if (!want[r].keep_max)
			rl.rlim_max = want[r].max;
		if (!want[r].keep_cur)
			rl.rlim_cur = want[r].cur;
		if (rl.rlim_cur > rl.rlim_max)
			rl.rlim_cur = rl.rlim_max;      /* (a soft limit above a new hard one) */
		setrlimit(resources[r].res, &rl);
	}
}

/* ----------------------------------------------------------- sessions */

void auth_session(void)
{
	for (int fd = 0; fd < 3; fd++) {
		if (isatty(fd)) {
			vfs_mount_file("/dev/tty", fd, "terminal");
			break;
		}
	}

	/* Not a home of "/" (nobody's): that would be /tmp itself. */
	struct passwd *pw = getpwuid(getuid());
	char tmp[PATH_MAX];
	struct stat st;
	if (pw)
		apply_limits(pw);
	if (!pw || !pw->pw_dir[0] || strcmp(pw->pw_dir, "/") == 0 ||
	    snprintf(tmp, sizeof(tmp), "%s/tmp", pw->pw_dir) >= (int)sizeof(tmp))
		return;
	if (mkdir(tmp, 0700) < 0 && errno != EEXIST)
		return;
	/* Only a directory of the user's own: never one another may change. */
	if (lstat(tmp, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == getuid() &&
	    !(st.st_mode & 022))
		vfs_bind("/tmp", tmp);
}

/* Append a string and its '\0' to buf; false if it does not fit. */
static bool put(char *buf, size_t *len, const char *s)
{
	size_t n = strlen(s) + 1;
	if (*len + n > SUDO_MAX)
		return false;
	memcpy(buf + *len, s, n);
	*len += n;
	return true;
}

static long sudo(const char *user, const char *password, const char *cwd,
		 const char *path, char *const argv[], int *pid)
{
	char here[PATH_MAX];
	unsigned mask = 0;
	size_t len = 0;
	long r;
	int auth = server();

	if (auth < 0)
		return auth;
	if (!cwd && !(cwd = getcwd(here, sizeof(here))))
		return -errno;

	/*
	 * Our descriptors, for the command (see servers/authd/sudo.c).  If
	 * authd had died, the first fails, and all is begun again with the
	 * new one; after that, a failure may mean the command was run.
	 */
	for (int fd = 0; fd < 3; fd++) {
		struct spawn_fd sf;
		if (spawn_fd(fd, &sf) < 0)
			continue;
		unsigned kind = sf.memobj ? SUDO_FD_MEMOBJ : sf.klog ? SUDO_FD_KLOG : 0;
		struct ipc_msg m = { .tag = AUTH_SUDO_FD | IPC_TAG_HANDLE,
				     .w = { fd | kind, sf.flags, sf.offset, sf.handle } };
		if ((r = ipc_rpc(auth, &m)) < 0 && !mask && again(r, auth) &&
		    (auth = server()) >= 0)
			r = ipc_rpc(auth, &m);
		if (r < 0)
			return r;
		mask |= 1u << fd;
	}

	char *buf = malloc(SUDO_MAX);
	if (!buf)
		return -ENOMEM;
	const char *term = getenv("TERM");
	bool fits = put(buf, &len, user) && put(buf, &len, password ? password : "") &&
		    put(buf, &len, cwd) && put(buf, &len, term ? term : "") &&
		    put(buf, &len, path);
	for (char *const *a = argv; fits && *a; a++)
		fits = put(buf, &len, *a);
	struct ipc_msg m = { .tag = AUTH_SUDO_RUN, .w = { getpgrp(), mask },
			     .sbuf = buf, .slen = len };
	r = fits ? ipc_rpc(auth, &m) : -E2BIG;
	explicit_bzero(buf, len);
	free(buf);
	if (r < 0)
		return r;
	if (!(m.tag & IPC_TAG_HANDLE))
		return -EPROTO;
	if (pid)
		*pid = r;
	return m.w[3];
}

int auth_sudo(const char *user, const char *password, const char *cwd,
	      const char *path, char *const argv[], int *pid)
{
	return __seterr(sudo(user, password, cwd, path, argv, pid));
}

ssize_t auth_sudo_list(char *buf, size_t len)
{
	struct ipc_msg m;
	long r;
	for (int tries = 0; tries < 2; tries++) {
		int h = server();
		if (h < 0)
			return __seterr(h);
		m = (struct ipc_msg){ .tag = AUTH_SUDO_LIST };
		if (!again(r = ipc_rpc_str(h, &m, buf, len), h))
			break;
	}
	if (r < 0)
		return __seterr(r);
	return m.rlen;
}

int auth_passwd(const char *user, const char *old, const char *new)
{
	return __seterr(call(AUTH_PASSWD, user, new, old, NULL));
}

int auth_check(const char *user, const char *password)
{
	return __seterr(call(AUTH_CHECK, user, password, NULL, NULL));
}
