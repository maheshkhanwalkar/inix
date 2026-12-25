/*
 * cron: run the jobs of the crontabs (crontab(5)) when they are due, as
 * Vixie cron does.
 *
 * The system's crontab is /etc/crontab, with a user for each job; a
 * user's own is /var/cron/tabs/<user>.  Users change theirs through us
 * (crontab(1); CRON_* in <inix/proto.h>, at /srv/cron): Inix has no
 * set-user-id programs, so we ask who is asking, as authd does.  The
 * crontabs are read again each minute, so a change counts from the next.
 *
 * A job runs as its user, with sh -c, in their home directory, with
 * HOME, LOGNAME, USER, SHELL and PATH set, and the crontab's settings;
 * in the system's namespace, as sudo's commands run, and with our
 * resource limits.  What it writes, to standard output or error, goes
 * to the log (syslog, facility cron) a line at a time, and so does its
 * end, if it failed.  Each running job has a thread to see to that.
 *
 * Each minute is run once.  When the clock steps forward, the minutes
 * it skipped are run, up to an hour of them (beyond that, only the
 * present one).  When it steps back, as Vixie cron has it, jobs that run
 * often (their minute or hour "*") go on as ever, but those at a set
 * time are not run again until the clock is past where it was; unless
 * it went back more than 3 hours, which starts afresh.  @reboot jobs run
 * when we start.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/spawn.h>
#include <inix/sys.h>
#include <inix/thread.h>
#include "cron.h"

#define NS              1000000000ll
#define MINUTE_NS       (60 * NS)
#define CATCH_UP        60              /* minutes skipped that are still run */
#define STEP_BACK       (3 * 60)        /* minutes back still kept track of */
#define MAX_ENVP        (MAX_ENV + 8)

static int64_t last_minute;             /* the last minute run (minutes since 1970) */
static int64_t ran_to;                  /* the latest minute run (after a step back) */

/* A whole file, '\0'-terminated (at most MAX_TAB bytes), or NULL. */
static char *read_file(const char *path)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return NULL;
	char *buf = malloc(MAX_TAB + 1);
	size_t len = 0;
	ssize_t n;
	while (buf && len < MAX_TAB && (n = read(fd, buf + len, MAX_TAB - len)) > 0)
		len += n;
	close(fd);
	if (buf)
		buf[len] = '\0';
	return buf;
}

/* Every job: the system's crontab's, then each user's. */
static struct job *load(void)
{
	struct job *all = NULL, **tail = &all;
	char *text, path[PATH_MAX];
	int bad;

	if ((text = read_file(SYSTEM_TAB))) {
		if ((bad = tab_parse(text, NULL, true, tail)))
			syslog(LOG_ERR, "%s:%d: not a job or a setting", SYSTEM_TAB, bad);
		free(text);
	}
	DIR *d = opendir(TABS);
	struct dirent *e;
	while (d && (e = readdir(d))) {
		while (*tail)
			tail = &(*tail)->next;
		if (e->d_name[0] == '.' || !getpwnam(e->d_name))
			continue;
		snprintf(path, sizeof(path), "%s/%s", TABS, e->d_name);
		if (!(text = read_file(path)))
			continue;
		if ((bad = tab_parse(text, e->d_name, false, tail)))
			syslog(LOG_ERR, "%s:%d: not a job or a setting", path, bad);
		free(text);
	}
	if (d)
		closedir(d);
	return all;
}

/* A running job: its process, and the pipes to it. */
struct run {
	int proc, in, out;
	char user[32];
	char *input;
	char command[64];               /* (for the log: the start of it) */
};

/* Feed the job its input, log what it writes, and how it ended. */
static void watch(void *arg)
{
	struct run *r = arg;
	char buf[1024];
	size_t len = 0;
	ssize_t n;

	if (r->in >= 0) {
		if (r->input)
			(void)write(r->in, r->input, strlen(r->input));
		close(r->in);
	}
	while ((n = read(r->out, buf + len, sizeof(buf) - 1 - len)) > 0) {
		len += n;
		buf[len] = '\0';
		char *line = buf, *nl;
		while ((nl = strchr(line, '\n')) || (line == buf && len == sizeof(buf) - 1)) {
			if (nl)
				*nl = '\0';
			syslog(LOG_NOTICE, "(%s) %s", r->user, line);
			line = nl ? nl + 1 : buf + len;
		}
		len -= line - buf;
		memmove(buf, line, len);
	}
	if (len) {
		buf[len] = '\0';
		syslog(LOG_NOTICE, "(%s) %s", r->user, buf);
	}
	close(r->out);
	int status = proc_wait(r->proc);
	if (WIFSIGNALED(status))
		syslog(LOG_NOTICE, "(%s) %s: killed by signal %d", r->user, r->command,
		       WTERMSIG(status));
	else if (WEXITSTATUS(status))
		syslog(LOG_NOTICE, "(%s) %s: exit status %d", r->user, r->command,
		       WEXITSTATUS(status));
	sys_handle_close(r->proc);
	free(r->input);
	free(r);
}

/* The credentials of a user (their groups too), as authd gives them. */
static void user_cred(const struct passwd *pw, struct cred *cr)
{
	gid_t groups[CRED_NGROUPS + 1];
	int n = CRED_NGROUPS + 1;
	*cr = (struct cred){ .uid = pw->pw_uid, .gid = pw->pw_gid };
	getgrouplist(pw->pw_name, pw->pw_gid, groups, &n);
	for (int i = 1; i < n && i <= CRED_NGROUPS; i++)
		cr->groups[cr->ngroups++] = groups[i];
}

static void start(const struct job *j)
{
	struct passwd *pw = getpwnam(j->user);
	if (!pw) {
		syslog(LOG_ERR, "(%s) no such user", j->user);
		return;
	}
	struct run *r = calloc(1, sizeof(*r));
	int in[2] = { -1, -1 }, out[2] = { -1, -1 };
	if (!r || pipe2(out, O_CLOEXEC) < 0 || (j->input && pipe2(in, O_CLOEXEC) < 0)) {
		syslog(LOG_ERR, "(%s) cannot start a job: %s", j->user, strerror(errno));
		goto fail;
	}

	char home[PATH_MAX + 8], logname[64], user[64];
	char *envp[MAX_ENVP], *argv[] = { "sh", "-c", j->command, NULL };
	int ne = 0;
	snprintf(home, sizeof(home), "HOME=%s", pw->pw_dir);
	snprintf(logname, sizeof(logname), "LOGNAME=%s", pw->pw_name);
	snprintf(user, sizeof(user), "USER=%s", pw->pw_name);
	envp[ne++] = home;
	envp[ne++] = logname;
	envp[ne++] = user;
	envp[ne++] = "SHELL=/bin/sh";
	envp[ne++] = "PATH=/bin:/sbin";
	for (int i = 0; j->env[i] && ne < MAX_ENVP - 1; i++)
		envp[ne++] = j->env[i];
	envp[ne] = NULL;

	/* Its input: the job's, or none (/dev/null); its output to us. */
	struct spawn_fd fds[3];
	int null = j->input ? -1 : open("/dev/null", O_RDONLY | O_CLOEXEC);
	if (spawn_fd(j->input ? in[0] : null, &fds[0]) < 0 || spawn_fd(out[1], &fds[1]) < 0) {
		syslog(LOG_ERR, "(%s) cannot start a job: no descriptors", j->user);
		if (null >= 0)
			close(null);
		goto fail;
	}
	fds[0].fd = 0;
	fds[1].fd = 1;
	fds[2] = fds[1];
	fds[2].fd = 2;

	struct cred cred;
	user_cred(pw, &cred);
	struct spawn_opts opts = { .cred = &cred, .cwd = pw->pw_dir, .fds = fds, .nfds = 3 };
	syslog(LOG_INFO, "(%s) CMD (%s)", j->user, j->command);
	r->proc = spawnve("/bin/sh", argv, envp, &opts);
	if (null >= 0)
		close(null);
	if (r->proc < 0) {
		syslog(LOG_ERR, "(%s) cannot start a job: %s", j->user, strerror(-r->proc));
		goto fail;
	}
	close(out[1]);
	if (in[0] >= 0)
		close(in[0]);
	r->in = in[1];
	r->out = out[0];
	snprintf(r->user, sizeof(r->user), "%s", j->user);
	snprintf(r->command, sizeof(r->command), "%s", j->command);
	r->input = j->input ? strdup(j->input) : NULL;
	if (thread_create(watch, r, 0) < 0) {
		/* (Nobody to read it: let it go, unwatched.) */
		close(r->out);
		if (r->in >= 0)
			close(r->in);
		sys_handle_close(r->proc);
		free(r->input);
		free(r);
	}
	return;
fail:
	for (int i = 0; i < 2; i++) {
		if (in[i] >= 0)
			close(in[i]);
		if (out[i] >= 0)
			close(out[i]);
	}
	free(r);
}

/* Run what is due in the minutes since the last, and say when the next one starts. */
static uint64_t tick(uint64_t now)
{
	int64_t rt = sys_realtime(), minute = rt / MINUTE_NS;

	if (minute != last_minute) {
		int64_t from;
		if (minute < last_minute) {             /* stepped back */
			from = minute;
			if (ran_to - minute > STEP_BACK)
				ran_to = minute - 1;
		} else {
			from = minute - last_minute > CATCH_UP ? minute : last_minute + 1;
		}
		struct job *jobs = load();
		for (int64_t m = from; m <= minute; m++) {
			time_t t = m * 60;
			struct tm tm;
			localtime_r(&t, &tm);
			for (struct job *j = jobs; j; j = j->next)
				if (job_due(j, &tm) && (m > ran_to || j->often))
					start(j);
		}
		tab_free(jobs);
		last_minute = minute;
		if (minute > ran_to)
			ran_to = minute;
	}
	/* (a millisecond into it, so as to be in it) */
	return now + (uint64_t)((minute + 1) * MINUTE_NS - rt) + 1000000;
}

/* ----------------------------------------------------- the service */

/*
 * May the caller change or read user's crontab?  Their own, or root's
 * anyone's; nobody in a process domain, whose users are not ours.
 */
static long allowed(uint64_t token, const char *user)
{
	struct cred cr;
	struct passwd *pw;
	if (sys_ipc_cred(token, &cr) < 0)
		return -ESRCH;
	if (cr.domain)
		return -EPERM;
	if (!(pw = getpwnam(user)))
		return -ESRCH;
	return cred_is_root(&cr) || cr.uid == pw->pw_uid ? 0 : -EPERM;
}

/* Write the crontab as a new file, then rename it over the old. */
static long put(const char *user, const char *text, size_t len)
{
	char path[PATH_MAX], tmp[PATH_MAX + 8];
	snprintf(path, sizeof(path), "%s/%s", TABS, user);
	snprintf(tmp, sizeof(tmp), "%s.new", path);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0)
		return -errno;
	long r = write(fd, text, len) == (ssize_t)len && fsync(fd) == 0 ? 0 : -EIO;
	close(fd);
	if (r == 0 && rename(tmp, path) < 0)
		r = -errno;
	if (r < 0)
		unlink(tmp);
	return r;
}

static long request(struct ipc_msg *req, void *data, struct ipc_msg *reply)
{
	char *buf = data, path[PATH_MAX];
	size_t ulen = strnlen(buf, req->rlen);
	long r;

	if (req->tag & IPC_TAG_HANDLE)
		return -EINVAL;
	buf[req->rlen] = '\0';
	if (ulen == 0 || ulen >= 32 || strchr(buf, '/') || buf[0] == '.')
		return -EINVAL;
	if ((r = allowed(req->token, buf)) < 0)
		return r;
	snprintf(path, sizeof(path), "%s/%s", TABS, buf);

	switch (IPC_LABEL(req->tag)) {
	case CRON_GET: {
		char *text = read_file(path);
		if (!text)
			return errno == ENOENT ? -ENOENT : -EIO;
		size_t len = strlen(text);
		memcpy(buf, text, len);         /* (MAX_TAB fits) */
		free(text);
		reply->sbuf = buf;
		reply->slen = len;
		return 0;
	}
	case CRON_PUT: {
		const char *text = buf + ulen + 1;
		size_t len = ulen < req->rlen ? req->rlen - ulen - 1 : 0;
		struct job *jobs;
		if (len > MAX_TAB || memchr(text, '\0', len))
			return -EINVAL;
		int bad = tab_parse(text, buf, false, &jobs);
		tab_free(jobs);
		if (bad) {
			reply->w[1] = bad;
			return -EINVAL;
		}
		if ((r = put(buf, text, len)) == 0)
			syslog(LOG_INFO, "(%s) new crontab", buf);
		return r;
	}
	case CRON_REMOVE:
		if (unlink(path) < 0)
			return -errno;
		syslog(LOG_INFO, "(%s) crontab removed", buf);
		return 0;
	default:
		return -ENOSYS;
	}
}

int main(void)
{
	static char buf[MAX_TAB + 64];
	int ep = sys_endpoint_create();

	openlog("cron", LOG_PID, LOG_CRON);
	int h = ep < 0 ? ep : sys_handle_dup(ep, BADGE_SERVICE);
	if (h < 0 || ns_register("cron", h) < 0) {
		fprintf(stderr, "cron: cannot serve /srv/cron\n");
		return 1;
	}
	sys_handle_close(h);
	signal(SIGPIPE, SIG_IGN);
	mkdir("/var/cron", 0755);
	mkdir(TABS, 0700);

	struct job *jobs = load();
	for (struct job *j = jobs; j; j = j->next)
		if (j->reboot)
			start(j);
	tab_free(jobs);
	last_minute = ran_to = sys_realtime() / MINUTE_NS;
	syslog(LOG_INFO, "start");
	server_run_timer(ep, buf, sizeof(buf) - 1, request, tick);
}
