/*
 * authd: the authentication server.
 *
 * The one program that reads /etc/shadow.  Running as root, it checks
 * passwords for others and, when one is right, changes the caller's
 * credentials (SYS_ipc_setcred).  That is how login and su become a
 * user: Inix has no set-user-id programs.  For sudo, it starts the
 * command itself, as /etc/sudoers allows (sudo.c).
 *
 *   AUTH_BECOME  "user[\0password]"    the caller becomes user, in a
 *                                      fresh namespace
 *   AUTH_PASSWD  "user\0new[\0old]"    change user's password
 *   AUTH_CHECK   "user\0password"     is it user's password?  For PAM
 *                                      (a screen locker, a login screen):
 *                                      root may ask, and the user
 *   AUTH_SUDO_*                        see sudo.c
 *
 * A password sent is always checked, even for root: login runs as root.
 * Root may leave it out.  A wrong one is answered after a second, to
 * slow guessing down (see refuse()).
 *
 * A caller in a process domain (<sys/proc.h>) may become another user,
 * staying in its domain and namespace, but may not sudo (what we start
 * is the system's), and its root is not root to the password file.
 */
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <signal.h>
#include <shadow.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>
#include <inix/ipc.h>
#include <inix/passwd.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include "authd.h"

#define SHADOW     "/etc/shadow"
#define SHADOW_NEW "/etc/shadow.new"
#define MAX_FIELDS 3

bool password_ok(const char *user, const char *password)
{
	struct spwd *sp = getspnam(user);
	return sp && pw_check(password, sp->sp_pwdp);
}

/*
 * Slowing guessing down.  A wrong password bars its caller's user from
 * guessing that user's password again for a second: guesses made
 * meanwhile are not checked, and are refused once the second is over.
 * So each guesses once a second at most, however many threads it has.
 *
 * The refusals are answered later (SERVER_DEFER, then tick()) rather
 * than slept on, so nobody else waits for them.  Only users who exist
 * are barred, which keeps the table to a few entries for each caller;
 * should it be full all the same, guesses go unchecked: we fail closed.
 */
#define BAR_NS      1000000000ull
#define MAX_BARRED  64
#define MAX_DELAYED 64

static struct bar {
	uid_t caller;
	char user[LOGIN_NAME_MAX];
	uint64_t until;                 /* 0: a free entry */
} barred[MAX_BARRED];

static struct {
	uint64_t token;                 /* 0: a free entry */
	uint64_t due;
} delayed[MAX_DELAYED];

/* The bar on caller's guessing user's password, or a free entry (or NULL). */
static struct bar *bar_find(uid_t caller, const char *user, uint64_t now)
{
	struct bar *spare = NULL;
	for (int i = 0; i < MAX_BARRED; i++) {
		struct bar *b = &barred[i];
		if (b->until <= now)
			b->until = 0;           /* (over) */
		if (b->until && b->caller == caller && strcmp(b->user, user) == 0)
			return b;
		if (!b->until && !spare)
			spare = b;
	}
	return spare;
}

bool guess_barred(uid_t caller, const char *user)
{
	struct bar *b = bar_find(caller, user, sys_clock());
	return !b || b->until;
}

long refuse(uint64_t token, uid_t caller, const char *user)
{
	uint64_t now = sys_clock();
	struct bar *b = bar_find(caller, user, now);
	if (b && !b->until && strlen(user) < sizeof(b->user)) {
		*b = (struct bar){ .caller = caller, .until = now + BAR_NS };
		strcpy(b->user, user);
	}
	for (int i = 0; i < MAX_DELAYED; i++) {
		if (!delayed[i].token) {
			delayed[i].token = token;
			delayed[i].due = b && b->until ? b->until : now + BAR_NS;
			return SERVER_DEFER;
		}
	}
	return -EACCES;                 /* (too many waiting: no need to keep them) */
}

/* Answer the refusals that are due; the time of the next, or 0. */
static uint64_t tick(uint64_t now)
{
	uint64_t next = 0;
	for (int i = 0; i < MAX_DELAYED; i++) {
		if (!delayed[i].token)
			continue;
		if (delayed[i].due <= now) {
			ipc_reply(delayed[i].token, &(struct ipc_msg){ .w = { -EACCES } });
			delayed[i].token = 0;
		} else if (!next || delayed[i].due < next) {
			next = delayed[i].due;
		}
	}
	return next;
}

void user_cred(const struct passwd *pw, struct cred *cr)
{
	gid_t groups[NGROUPS_MAX + 1];
	int n = NGROUPS_MAX + 1;
	char name[64];

	*cr = (struct cred){ .uid = pw->pw_uid, .gid = pw->pw_gid };
	strlcpy(name, pw->pw_name, sizeof(name));
	getgrouplist(name, pw->pw_gid, groups, &n);     /* groups[0] is pw_gid */
	for (int i = 1; i < n && i <= CRED_NGROUPS; i++)
		cr->groups[cr->ngroups++] = groups[i];
}

/*
 * The caller becomes pw's user, and gets a namespace to go with it
 * (share/doc/namespaces.md): not the one it has, which whoever it was
 * may have arranged to fool the new user, but one layered on the
 * system's, for the session's own /dev/tty and /tmp (auth_session).
 * Its changes stay its own, root's too.
 */
static long become(uint64_t token, const struct passwd *pw, struct ipc_msg *reply)
{
	struct cred cr, caller;
	if (sys_ipc_cred(token, &caller) < 0)
		return -ESRCH;
	/*
	 * A caller confined to a process domain keeps its namespace: one of
	 * the system's would take it out of what it was confined to.
	 */
	int ns = caller.domain ? 0 : ns_fork();
	if (ns < 0)
		return -errno;
	user_cred(pw, &cr);
	long r = sys_ipc_setcred(token, &cr);
	if (r < 0) {
		if (ns)
			sys_handle_close(ns);
		return r;
	}
	if (ns) {
		reply->tag = IPC_TAG_HANDLE;
		reply->w[3] = ns;       /* (moved to the caller) */
	}
	return 0;
}

/*
 * Replace the user's hash in /etc/shadow (adding a line if they have
 * none): write a new file, on the disk before it is renamed over the old
 * one, so that a crash leaves one or the other whole.  (Only we write
 * it, one request at a time: the new file's name may be fixed.)
 */
static long set_password(const char *user, const char *hash)
{
	char *line = NULL;
	size_t cap = 0, ulen = strlen(user);
	bool found = false;
	long r = 0;

	FILE *in = fopen(SHADOW, "r");
	int fd = open(SHADOW_NEW, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	FILE *out = fd >= 0 ? fdopen(fd, "w") : NULL;
	if (!out) {
		r = -errno;
		if (fd >= 0)
			close(fd);
		if (in)
			fclose(in);
		return r;
	}
	while (in && getline(&line, &cap, in) > 0) {        /* (lines of any length) */
		if (strncmp(line, user, ulen) == 0 && line[ulen] == ':') {
			/* Keep the fields after the hash, if any. */
			char *rest = strchr(line + ulen + 1, ':');
			fprintf(out, "%s:%s%s", user, hash, rest ? rest : "\n");
			found = true;
		} else {
			fputs(line, out);
		}
	}
	if (!found)
		fprintf(out, "%s:%s:::::::\n", user, hash);     /* (shadow(5): nine fields) */
	free(line);
	if (in)
		fclose(in);
	if (fflush(out) != 0 || ferror(out) || fsync(fd) < 0)
		r = -EIO;
	fclose(out);
	if (r == 0 && rename(SHADOW_NEW, SHADOW) < 0)
		r = -errno;
	if (r < 0)
		unlink(SHADOW_NEW);
	return r;
}

static long check(const struct ipc_msg *req, char *buf, uint64_t token, struct ipc_msg *reply)
{
	char *f[MAX_FIELDS] = { 0 };
	struct cred cr;
	struct passwd *pw;
	int n = 0;

	/* Split the strings. */
	for (size_t i = 0; i < req->rlen && n < MAX_FIELDS; i += strlen(buf + i) + 1)
		f[n++] = buf + i;
	if (n < 1 || sys_ipc_cred(token, &cr) < 0)
		return -EINVAL;

	switch (IPC_LABEL(req->tag)) {
	case AUTH_BECOME:
		/* f[1]: the password, which only root may leave out */
		if (!(pw = getpwnam(f[0])))
			return -EACCES;
		if (n < 2)
			return cr.uid == 0 ? become(token, pw, reply) : -EACCES;
		if (guess_barred(cr.uid, f[0]) || !password_ok(f[0], f[1]))
			return refuse(token, cr.uid, f[0]);
		return become(token, pw, reply);
	case AUTH_PASSWD: {
		/* f[1]: the new password; f[2]: the old one, which only root may leave out */
		char hash[PW_HASH_MAX];
		long r;
		if (n < 2 || !*f[1])
			return -EINVAL;
		pw = getpwnam(f[0]);
		/* (Root of a domain is not root here: the passwords are the system's.) */
		if (!pw || (!cred_is_root(&cr) && cr.uid != pw->pw_uid) || (n < 3 && !cred_is_root(&cr)))
			return -EACCES;
		if (n >= 3 && (guess_barred(cr.uid, f[0]) || !password_ok(f[0], f[2])))
			return refuse(token, cr.uid, f[0]);
		if ((r = pw_hash(f[1], hash, sizeof(hash))) < 0)
			return r;
		r = set_password(f[0], hash);
		explicit_bzero(hash, sizeof(hash));
		return r;
	}
	case AUTH_CHECK:
		/* Root's question, or the user's own (EPERM: not ours to ask). */
		if (n < 2)
			return -EINVAL;
		if (!(pw = getpwnam(f[0])))
			return -EACCES;
		if (!cred_is_root(&cr) && cr.uid != pw->pw_uid)
			return -EPERM;
		if (guess_barred(cr.uid, f[0]) || !password_ok(f[0], f[1]))
			return refuse(token, cr.uid, f[0]);
		return 0;
	default:
		return -ENOSYS;
	}
}

/* Bulk data: NUL separated strings, which we terminate. */
static long request(struct ipc_msg *req, void *data, struct ipc_msg *reply)
{
	char *buf = data;
	struct cred cr;
	long r;

	buf[req->rlen] = '\0';
	switch (IPC_LABEL(req->tag)) {
	case AUTH_SUDO_FD:
	case AUTH_SUDO_RUN:
	case AUTH_SUDO_LIST:
		/*
		 * Not for a process domain: what we start is in ours, the
		 * system's, and in our namespace.
		 */
		r = sys_ipc_cred(req->token, &cr);
		if (r >= 0 && cr.domain)
			r = -EPERM;
		if (r >= 0)
			r = sudo_request(req, buf, &cr, r, reply);
		break;
	default:
		r = req->tag & IPC_TAG_HANDLE ? -EINVAL : check(req, buf, req->token, reply);
	}
	explicit_bzero(buf, req->rlen);         /* passwords */
	return r;
}

int main(void)
{
	static char buf[16 * 1024];             /* (sudo's arguments) */
	int ep = sys_endpoint_create();

	openlog(NULL, 0, LOG_AUTH);
	/* Commands we start for sudo are their callers' to wait for. */
	signal(SIGCHLD, SIG_IGN);
	if (ep < 0 || server_announce(ep) < 0)
		return 1;
	server_run_timer(ep, buf, sizeof(buf) - 1, request, tick);
}
