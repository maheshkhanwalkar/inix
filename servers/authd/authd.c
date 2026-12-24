/*
 * authd: the authentication server.
 *
 * The one program that reads /etc/shadow.  Running as root, it checks
 * passwords for others and, when one is right, changes the caller's
 * credentials (SYS_ipc_setcred).  That is how login and su become a
 * user: Inix has no set-user-id programs.  For sudo, it starts the
 * command itself, as /etc/sudoers allows (sudo.c).
 *
 *   AUTH_BECOME  "user[\0password]"    the caller becomes user
 *   AUTH_PASSWD  "user\0new[\0old]"    change user's password
 *   AUTH_SUDO_*                        see sudo.c
 *
 * A password sent is always checked, even for root: login runs as root.
 * Root may leave it out.  A wrong one is answered after a second, to
 * slow guessing down (which delays everyone: the server is one thread).
 */
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <signal.h>
#include <shadow.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

void slow_down(void)
{
	sys_sleep(1000000000ull);       /* (delays everyone: we are one thread) */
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

/* Give the caller the credentials of user pw. */
static long become(uint64_t token, const struct passwd *pw)
{
	struct cred cr;
	user_cred(pw, &cr);
	return sys_ipc_setcred(token, &cr);
}

/*
 * Replace the user's hash in /etc/shadow (adding a line if they have
 * none): write a new file, then rename it over the old one, so that a
 * crash leaves one or the other.
 */
static long set_password(const char *user, const char *hash)
{
	char line[512];
	size_t ulen = strlen(user);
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
	while (in && fgets(line, sizeof(line), in)) {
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
	if (in)
		fclose(in);
	if (fflush(out) != 0 || ferror(out))
		r = -EIO;
	fclose(out);
	if (r == 0 && rename(SHADOW_NEW, SHADOW) < 0)
		r = -errno;
	if (r < 0)
		unlink(SHADOW_NEW);
	return r;
}

static long check(const struct ipc_msg *req, char *buf, uint64_t token)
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
		pw = getpwnam(f[0]);
		if (!pw || (n < 2 ? cr.uid != 0 : !password_ok(f[0], f[1])))
			break;
		return become(token, pw);
	case AUTH_PASSWD: {
		/* f[1]: the new password; f[2]: the old one, which only root may leave out */
		char hash[PW_HASH_MAX];
		long r;
		if (n < 2 || !*f[1])
			return -EINVAL;
		pw = getpwnam(f[0]);
		if (!pw || (cr.uid != 0 && cr.uid != pw->pw_uid) ||
		    (n < 3 ? cr.uid != 0 : !password_ok(f[0], f[2])))
			break;
		if ((r = pw_hash(f[1], hash, sizeof(hash))) < 0)
			return r;
		r = set_password(f[0], hash);
		explicit_bzero(hash, sizeof(hash));
		return r;
	}
	default:
		return -ENOSYS;
	}
	slow_down();
	return -EACCES;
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
		r = sys_ipc_cred(req->token, &cr);
		if (r >= 0)
			r = sudo_request(req, buf, &cr, r, reply);
		break;
	default:
		r = req->tag & IPC_TAG_HANDLE ? -EINVAL : check(req, buf, req->token);
	}
	explicit_bzero(buf, req->rlen);         /* passwords */
	return r;
}

int main(void)
{
	static char buf[16 * 1024];             /* (sudo's arguments) */
	int ep = sys_endpoint_create();

	/* Commands we start for sudo are their callers' to wait for. */
	signal(SIGCHLD, SIG_IGN);
	if (ep < 0 || server_announce(ep) < 0)
		return 1;
	server_run(ep, buf, sizeof(buf) - 1, request);
}
