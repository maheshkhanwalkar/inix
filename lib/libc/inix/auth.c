/* Clients of the authentication server (see <inix/auth.h>). */
#include <errno.h>
#include <limits.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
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

/* The authentication server's handle, or -errno. */
static int server(void)
{
	static int auth;
	if (!auth) {
		int h = ns_lookup("auth", false);
		if (h < 0)
			return h;
		auth = h;
	}
	return auth;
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
	int auth = server();

	if (auth < 0)
		return auth;
	for (int i = 0; i < 3 && fields[i]; i++) {
		size_t n = strlen(fields[i]);
		if (n >= MAX_FIELD)
			return -ENAMETOOLONG;
		memcpy(buf + len, fields[i], n + 1);
		len += n + 1;
	}
	struct ipc_msg m = { .tag = label, .sbuf = buf, .slen = len };
	long r = ipc_rpc(auth, &m);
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

	/* Our descriptors, for the command (see servers/authd/sudo.c). */
	for (int fd = 0; fd < 3; fd++) {
		struct spawn_fd sf;
		if (spawn_fd(fd, &sf) < 0)
			continue;
		struct ipc_msg m = { .tag = AUTH_SUDO_FD, .w = { fd, sf.flags, sf.offset } };
		if (sf.handle) {
			m.tag |= IPC_TAG_HANDLE;
			m.w[3] = sf.handle;
		}
		if ((r = ipc_rpc(auth, &m)) < 0)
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
	int auth = server();
	if (auth < 0)
		return __seterr(auth);
	struct ipc_msg m = { .tag = AUTH_SUDO_LIST };
	long r = ipc_rpc_str(auth, &m, buf, len);
	if (r < 0)
		return __seterr(r);
	return m.rlen;
}

int auth_passwd(const char *user, const char *old, const char *new)
{
	return __seterr(call(AUTH_PASSWD, user, new, old, NULL));
}
