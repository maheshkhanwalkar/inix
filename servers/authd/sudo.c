/*
 * sudo, as authd does it.
 *
 * su can be given the target's credentials: it may then run anything,
 * and that is what was asked for.  sudo cannot, as a rule may allow some
 * commands only, and a program with root's credentials would run what
 * it liked.  So authd starts the command itself: it reads the file named,
 * checks /etc/sudoers (sudoers.c) and the caller's password, and spawns
 * it with the target's credentials, in the caller's working directory
 * and process group, with the caller's descriptors 0-2 and a fresh
 * environment.  The caller is given the process handle to wait for.
 *
 *   AUTH_SUDO_FD    one of the caller's descriptors 0-2: w0 the number
 *                   (and SUDO_FD_* for what its handle is), w1 its
 *                   flags, w2 its offset, and its handle
 *   AUTH_SUDO_RUN   "user\0password\0cwd\0TERM\0path\0argv...", with w0
 *                   the caller's process group and w1 the descriptors
 *                   it sent (bit n: fd n).  An empty password is none.
 *   AUTH_SUDO_LIST  the rules for the caller, as text
 *
 * A message carries one handle, hence AUTH_SUDO_FD.  The descriptors
 * wait in a slot, for the AUTH_SUDO_RUN from the same process (and
 * user), which uses them up; one left for longer than SLOT_LIFE is let go.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/spawn.h>
#include <inix/sys.h>
#include <inix/sys/spawn.h>
#include "authd.h"
#include "sudoers.h"

#define NSLOTS    8
#define SLOT_LIFE 10000000000ull        /* ns */
#define NFDS      3
#define MAX_ARGS  256
#define FIELDS    5                     /* before argv */
#define SAFE_PATH "/bin:/sbin"

struct slot {
	int pid;                        /* 0: free */
	uid_t uid;
	unsigned mask;                  /* bit n: fds[n] is there */
	uint64_t when;
	struct spawn_fd fds[NFDS];
};

static struct slot slots[NSLOTS];

static void slot_free(struct slot *s)
{
	for (int fd = 0; fd < NFDS; fd++)
		if ((s->mask & 1u << fd) && s->fds[fd].handle)
			sys_handle_close(s->fds[fd].handle);
	*s = (struct slot){ 0 };
}

/* The caller's slot, if it has one (or a new one, if 'create'). */
static struct slot *slot_find(int pid, uid_t uid, bool create)
{
	uint64_t now = sys_clock();
	struct slot *free = NULL, *oldest = &slots[0];

	for (struct slot *s = slots; s < slots + NSLOTS; s++) {
		if (s->pid && now - s->when > SLOT_LIFE)
			slot_free(s);
		if (s->pid == pid && s->uid == uid)
			return s;
		if (!s->pid && !free)
			free = s;
		if (s->when < oldest->when)
			oldest = s;
	}
	if (!create)
		return NULL;
	if (!free) {
		slot_free(oldest);
		free = oldest;
	}
	*free = (struct slot){ .pid = pid, .uid = uid, .when = now };
	return free;
}

static long sudo_fd(struct ipc_msg *req, const struct cred *cr, int pid)
{
	unsigned fd = req->w[0] & SUDO_FD_NUM;
	if (fd >= NFDS)
		return -EINVAL;
	struct slot *s = slot_find(pid, cr->uid, true);
	if ((s->mask & 1u << fd) && s->fds[fd].handle)
		sys_handle_close(s->fds[fd].handle);
	int h = server_take_handle(req);
	s->fds[fd] = (struct spawn_fd){ .fd = fd, .handle = h > 0 ? h : 0,
					.flags = req->w[1], .offset = req->w[2],
					.memobj = !!(req->w[0] & SUDO_FD_MEMOBJ),
					.klog = !!(req->w[0] & SUDO_FD_KLOG) };
	s->mask |= 1u << fd;
	return 0;
}

/* A copy of a passwd entry: getpw* keep theirs in one static place. */
struct user {
	struct passwd pw;
	char name[32], dir[128], shell[64];
};

static bool user_copy(struct user *u, const struct passwd *pw)
{
	if (!pw)
		return false;
	u->pw = *pw;
	strlcpy(u->name, pw->pw_name, sizeof(u->name));
	strlcpy(u->dir, pw->pw_dir, sizeof(u->dir));
	strlcpy(u->shell, *pw->pw_shell ? pw->pw_shell : "/bin/sh", sizeof(u->shell));
	u->pw.pw_name = u->name;
	u->pw.pw_dir = u->dir;
	u->pw.pw_shell = u->shell;
	u->pw.pw_passwd = "";
	return true;
}

/* Absolute, and without "." or ".." or empty components to fool a rule? */
static bool canonical(const char *path)
{
	if (path[0] != '/')
		return false;
	for (const char *s = path; *s; ) {
		s++;                            /* past the '/' */
		size_t n = strcspn(s, "/");
		if ((n == 0 && s[n]) || (n == 1 && s[0] == '.') ||
		    (n == 2 && s[0] == '.' && s[1] == '.'))
			return false;
		s += n;
	}
	return true;
}

/* The command's environment: little of the caller's, as sudo does. */
static char **environment(const struct user *target, const struct user *me,
			  const char *term, char *const argv[])
{
	static char buf[4096];
	static char *env[12];
	size_t at = 0;
	int n = 0;

#define PUT(...) do {                                                           \
		int k = snprintf(buf + at, sizeof(buf) - at, __VA_ARGS__);      \
		if (k < 0 || (size_t)k >= sizeof(buf) - at)                     \
			break;                                                  \
		env[n++] = buf + at;                                            \
		at += k + 1;                                                    \
	} while (0)

	PUT("PATH=%s", SAFE_PATH);
	PUT("HOME=%s", target->dir);
	PUT("USER=%s", target->name);
	PUT("LOGNAME=%s", target->name);
	PUT("SHELL=%s", target->shell);
	if (*term)
		PUT("TERM=%s", term);
	PUT("SUDO_USER=%s", me->name);
	PUT("SUDO_UID=%u", (unsigned)me->pw.pw_uid);
	PUT("SUDO_GID=%u", (unsigned)me->pw.pw_gid);
#undef PUT
	/* SUDO_COMMAND: the command line, cut short if need be. */
	if (at + sizeof("SUDO_COMMAND=") < sizeof(buf)) {
		char *s = buf + at;
		size_t room = sizeof(buf) - at;
		size_t len = strlcpy(s, "SUDO_COMMAND=", room);
		for (char *const *a = argv; *a && len < room; a++)
			len += snprintf(s + len, room - len, "%s%s", a == argv ? "" : " ", *a);
		env[n++] = s;
	}
	env[n] = NULL;
	return env;
}

static long sudo_run(struct ipc_msg *req, char *buf, const struct cred *cr, int pid,
		     struct ipc_msg *reply)
{
	char *f[FIELDS + MAX_ARGS + 1] = { 0 };
	struct spawn_fd fds[NFDS];
	struct user me, target;
	int n = 0, nfds = 0;

	/* The descriptors sent before: all of them, and these only. */
	struct slot *s = slot_find(pid, cr->uid, false);
	unsigned mask = req->w[1];
	if ((s ? s->mask : 0) != mask) {
		if (s)
			slot_free(s);
		return -EINVAL;
	}
	for (int fd = 0; fd < NFDS; fd++)
		if (mask & 1u << fd)
			fds[nfds++] = s->fds[fd];

	size_t i;
	for (i = 0; i < req->rlen && n < FIELDS + MAX_ARGS; i += strlen(buf + i) + 1)
		f[n++] = buf + i;
	f[n] = NULL;
	long r = -E2BIG;
	if (i < req->rlen)
		goto out;
	r = -EINVAL;
	char *password = f[1], *cwd = f[2], *term = f[3], *path = f[4], **argv = f + FIELDS;
	if (n <= FIELDS || !canonical(path) || cwd[0] != '/' || (int)req->w[0] <= 0)
		goto out;
	r = -ESRCH;
	if (!user_copy(&me, getpwuid(cr->uid)) || !user_copy(&target, getpwnam(f[0])))
		goto out;

	/* Root may; others as the rules say. */
	if (cr->uid != 0) {
		enum sudo_verdict v = sudoers_check(&me.pw, &target.pw, path, argv);
		r = -EPERM;
		if (v == SUDO_DENY)
			goto out;
		r = -EAGAIN;
		if (v == SUDO_PASSWD && !*password)
			goto out;
		if (v == SUDO_PASSWD && (guess_barred(cr->uid, me.name) ||
					 !password_ok(me.name, password))) {
			r = refuse(req->token, cr->uid, me.name);
			goto out;
		}
	}

	/* A program, executable by someone: we read it as root. */
	struct stat st;
	if (stat(path, &st) < 0) {
		r = -errno;
		goto out;
	}
	r = -EACCES;
	if (!S_ISREG(st.st_mode) || !(st.st_mode & 0111))
		goto out;

	struct cred cred;
	user_cred(&target.pw, &cred);
	int child = 0;
	struct spawn_opts opts = {
		.cred = &cred,
		.cwd = cwd,
		.fds = fds,
		.nfds = nfds,
		.flags = SPAWN_SETPGID,
		.pgid = req->w[0],
		.pid = &child,
	};
	r = spawnve(path, argv, environment(&target, &me, term, argv), &opts);
	if (r >= 0) {
		reply->tag = IPC_TAG_HANDLE;
		reply->w[3] = r;                /* moved to the caller */
		r = child;
	}
out:
	if (s)
		slot_free(s);                   /* the child has its own copies */
	return r;
}

long sudo_request(struct ipc_msg *req, char *buf, const struct cred *cr, int pid,
		  struct ipc_msg *reply)
{
	static char list[4096];
	struct user me;

	switch (IPC_LABEL(req->tag)) {
	case AUTH_SUDO_FD:
		return sudo_fd(req, cr, pid);
	case AUTH_SUDO_RUN:
		return sudo_run(req, buf, cr, pid, reply);
	case AUTH_SUDO_LIST:
		if (!user_copy(&me, getpwuid(cr->uid)))
			return -ESRCH;
		reply->sbuf = list;
		reply->slen = sudoers_list(&me.pw, list, sizeof(list));
		return reply->slen;
	}
	return -ENOSYS;
}
