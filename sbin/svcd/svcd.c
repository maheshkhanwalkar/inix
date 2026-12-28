/*
 * svcd: keeps the system's daemons running.
 *
 * /etc/svc.conf lists them (svc.conf(5)), a line each:
 *
 *	name        options                 command
 *	cron        -                       /sbin/cron
 *	httpd       user=www,needs=/www     /local/bin/httpd -f
 *
 * We start each in turn, in the foreground (a daemon must not go into
 * the background itself, or it would seem to have exited), with
 * "sh -c 'exec command'", so that the command is a shell command and
 * the process is the daemon's own.  A service is its process group:
 * stopping it signals the group, and when its first process exits,
 * what else of the group is left is sent SIGTERM.  Its standard input is /dev/null;
 * what it writes to its standard output and error is logged, a line at
 * a time, as "name[pid]: line".  When one exits we log how, and start
 * it again: after a second, and if it keeps exiting within 10 s of
 * starting, after twice as long each time, up to a minute.  One whose
 * needs= paths are not there yet is tried again every 10 s.
 *
 * svc(8) asks us how they are and has us start, stop or restart one,
 * or read the file again (SVC_*, <inix/proto.h>), at /srv/svc.  init
 * starts us after /etc/rc, and again if we die; our standard error is
 * the kernel's message buffer (init's servers' log), so what we log
 * is kept even while syslogd, a service of ours, is not there.
 * shutdown(8) has us stop them all first (SVC_SHUTDOWN); so does
 * SIGTERM, and then we exit.  If we die, what we started runs on: the
 * svcd init starts again stops it first (/var/run/svcd.pids, which
 * /etc/rc removes at boot), so that none runs twice.
 *
 * Threads: the main one answers svc and starts what is due (the
 * server's tick); one reaps the services that exit; one per running
 * service logs its output.  The table is theirs under 'lock'.
 */
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>
#include <sys/wait.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/spawn.h>
#include <inix/sys.h>
#include <inix/sys/spawn.h>
#include <inix/sys/ucred.h>

#define CONF            "/etc/svc.conf"
#define PIDS            "/var/run/svcd.pids"    /* what runs, for the next of us */
#define MAX_SVCS        64
#define SEC             1000000000ull
#define FIRST_DELAY     (1 * SEC)       /* before starting one that exited again */
#define MAX_DELAY       (60 * SEC)      /* ... at most, doubling while it fails */
#define QUICK           (10 * SEC)      /* an exit sooner than this after starting fails */
#define NEEDS_POLL      (10 * SEC)      /* how often to look for what one needs */
#define STOP_WAIT       (10 * SEC)      /* from SIGTERM to SIGKILL */

enum state {
	DOWN,                   /* stopped (svc stop), or never to start */
	RUNNING,
	WAITING,                /* to start at 'next' */
	STOPPING,               /* SIGTERM sent; SIGKILL at 'next' */
};

struct svc {
	char name[32];
	char user[32];          /* "" for root */
	char needs[256];        /* paths, ':'-separated, that must be there */
	char cmd[512];
	bool used;
	bool wanted;            /* should be running */
	bool gone;              /* no longer in the file: dropped once down */
	enum state state;
	pid_t pid;              /* RUNNING, STOPPING */
	int proc;               /* ... its handle (kept: an exit is reported while it lasts) */
	uint64_t since;         /* when it started, or went down */
	uint64_t next;          /* WAITING, STOPPING: when to act */
	int fails;              /* quick exits in a row */
	int restarts;
	int status;             /* how it last exited, or -1 */
	char why[300];          /* WAITING: for what */
};

static struct svc svcs[MAX_SVCS];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t started = PTHREAD_COND_INITIALIZER;      /* the reaper's */
static int ep;
static volatile sig_atomic_t terminated;        /* stopping them all: SIGTERM, */
static volatile sig_atomic_t sigterm;           /* ... and then exiting */
static uint64_t shutdown_token;                 /* SVC_SHUTDOWN's, to answer when done */

/* ------------------------------------------------------------ the file */

/* Read the file into 'into': how many there are, or -1 (logged). */
static int read_conf(struct svc *into)
{
	FILE *f = fopen(CONF, "r");
	char line[1024];
	int n = 0, lineno = 0;

	if (!f) {
		if (errno == ENOENT)
			return 0;
		syslog(LOG_ERR, "%s: %m", CONF);
		return -1;
	}
	while (fgets(line, sizeof(line), f)) {
		lineno++;
		char *p = line + strspn(line, " \t");
		p[strcspn(p, "\n")] = '\0';
		if (!*p || *p == '#')
			continue;
		char *name = strsep(&p, " \t");
		char *opts = p ? strsep(&p, " \t") : NULL;
		while (opts && !*opts)          /* (more spaces) */
			opts = p ? strsep(&p, " \t") : NULL;
		char *cmd = p ? p + strspn(p, " \t") : NULL;
		struct svc s = { .status = -1 };
		bool ok = name && opts && cmd && *cmd && strlen(name) < sizeof(s.name) &&
			  strlen(cmd) < sizeof(s.cmd) && n < MAX_SVCS;
		for (int i = 0; ok && i < n; i++)
			ok = strcmp(into[i].name, name) != 0;
		char *o;
		while (ok && strcmp(opts, "-") != 0 && (o = strsep(&opts, ","))) {
			if (strncmp(o, "user=", 5) == 0 && strlen(o + 5) < sizeof(s.user))
				strcpy(s.user, o + 5);
			else if (strncmp(o, "needs=", 6) == 0 && strlen(o + 6) < sizeof(s.needs))
				strcpy(s.needs, o + 6);
			else
				ok = false;
			if (!opts)
				break;
		}
		if (!ok) {
			syslog(LOG_ERR, "%s:%d: not a service, or one too many", CONF, lineno);
			continue;
		}
		strcpy(s.name, name);
		strcpy(s.cmd, cmd);
		s.used = s.wanted = true;
		s.state = WAITING;
		strcpy(s.why, "to start");
		into[n++] = s;
	}
	fclose(f);
	return n;
}

static bool same(const struct svc *a, const struct svc *b)
{
	return !strcmp(a->user, b->user) && !strcmp(a->needs, b->needs) && !strcmp(a->cmd, b->cmd);
}

/* ----------------------------------------------------- starting, stopping */

/* Write down what runs; with lock held. */
static void save_pids(void)
{
	FILE *f = fopen(PIDS ".new", "w");
	if (!f)
		return;
	for (int i = 0; i < MAX_SVCS; i++)
		if (svcs[i].used && (svcs[i].state == RUNNING || svcs[i].state == STOPPING))
			fprintf(f, "%d %s\n", (int)svcs[i].pid, svcs[i].name);
	if (fclose(f) == 0)
		rename(PIDS ".new", PIDS);
}

/* Stop what an svcd before us left running (it died). */
static void stop_orphans(void)
{
	FILE *f = fopen(PIDS, "r");
	char name[32];
	int pid, n = 0;

	while (f && fscanf(f, "%d %31s", &pid, name) == 2)
		if (pid > 1 && kill(-pid, SIGTERM) == 0) {
			syslog(LOG_WARNING, "stopping %s[%d], left by the svcd before", name, pid);
			n++;
		}
	if (f)
		fclose(f);
	if (n) {
		sleep(2);
		f = fopen(PIDS, "r");
		while (f && fscanf(f, "%d %31s", &pid, name) == 2)
			if (pid > 1)
				kill(-pid, SIGKILL);
		if (f)
			fclose(f);
	}
	unlink(PIDS);
}

/* Each line of a service's output, logged as its. */
struct output {
	int fd;
	char name[32];
	pid_t pid;
};

static void *log_output(void *arg)
{
	struct output *o = arg;
	FILE *f = fdopen(o->fd, "r");
	char line[1024];

	while (f && fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\n")] = '\0';
		syslog(LOG_NOTICE, "%s[%d]: %s", o->name, (int)o->pid, line);
	}
	if (f)
		fclose(f);
	else
		close(o->fd);
	free(o);
	return NULL;
}

/* A path of s's needs that is not there, into missing; false if all are. */
static bool lacks(const struct svc *s, char *missing, size_t len)
{
	char needs[sizeof(s->needs)], *p = needs, *path;
	strcpy(needs, s->needs);
	while ((path = strsep(&p, ":")))
		if (*path && access(path, F_OK) < 0) {
			snprintf(missing, len, "%s", path);
			return true;
		}
	return false;
}

/* Start s (WAITING, its time come); with lock held. */
static void start(struct svc *s, uint64_t now)
{
	char missing[256];
	struct passwd *pw = NULL;
	int out[2];

	if (lacks(s, missing, sizeof(missing))) {
		snprintf(s->why, sizeof(s->why), "for %s", missing);
		s->next = now + NEEDS_POLL;
		return;
	}
	if (s->user[0] && !(pw = getpwnam(s->user))) {
		syslog(LOG_ERR, "%s: no user %s: not started", s->name, s->user);
		s->state = DOWN;
		return;
	}
	if (pipe2(out, O_CLOEXEC) < 0) {
		s->next = now + FIRST_DELAY;
		return;
	}
	char home[256], user[64], logname[64];
	snprintf(home, sizeof(home), "HOME=%s", pw ? pw->pw_dir : "/root");
	snprintf(user, sizeof(user), "USER=%s", pw ? pw->pw_name : "root");
	snprintf(logname, sizeof(logname), "LOGNAME=%s", pw ? pw->pw_name : "root");
	char *envp[] = { "PATH=/bin:/sbin", home, user, logname, "SHELL=/bin/sh", NULL };
	char exec[sizeof(s->cmd) + 8];
	snprintf(exec, sizeof(exec), "exec %s", s->cmd);

	/* Its own process group, no terminal, its output to us. */
	struct cred cr = { 0 };
	struct spawn_fd fds[3];
	int null = open("/dev/null", O_RDONLY | O_CLOEXEC), pid = -1;
	if (pw) {
		int ng = CRED_NGROUPS;
		cr.uid = pw->pw_uid;
		cr.gid = pw->pw_gid;
		if (getgrouplist(pw->pw_name, pw->pw_gid, (gid_t *)cr.groups, &ng) < 0)
			ng = CRED_NGROUPS;
		cr.ngroups = ng;
	}
	struct spawn_opts opts = {
		.priority = SPAWN_PRIO_DEFAULT, .flags = SPAWN_SETPGID, .pid = &pid,
		.cred = pw ? &cr : NULL, .cwd = pw ? pw->pw_dir : "/", .fds = fds, .nfds = 3,
	};
	int proc = -EBADF;
	if (null >= 0 && spawn_fd(null, &fds[0]) == 0 && spawn_fd(out[1], &fds[1]) == 0) {
		fds[0].fd = 0;
		fds[1].fd = 1;
		fds[2] = fds[1];
		fds[2].fd = 2;
		proc = spawnve("/bin/sh", (char *[]){ "sh", "-c", exec, NULL }, envp, &opts);
	}
	if (null >= 0)
		close(null);
	close(out[1]);
	if (proc < 0) {
		syslog(LOG_ERR, "%s: cannot start it: %s", s->name, strerror(-proc));
		close(out[0]);
		s->next = now + MAX_DELAY;
		return;
	}
	struct output *o = malloc(sizeof(*o));
	pthread_t t;
	if (o) {
		*o = (struct output){ .fd = out[0], .pid = pid };
		strcpy(o->name, s->name);
	}
	if (!o || pthread_create(&t, NULL, log_output, o) != 0) {
		close(out[0]);          /* (its output is lost: SIGPIPE) */
		free(o);
	} else {
		pthread_detach(t);
	}
	s->state = RUNNING;
	s->pid = pid;
	s->proc = proc;
	s->since = now;
	s->why[0] = '\0';
	save_pids();
	pthread_cond_signal(&started);
}

/* Stop s; with lock held. */
static void stop(struct svc *s, uint64_t now)
{
	s->wanted = false;
	if (s->state == RUNNING) {
		kill(-s->pid, SIGTERM);
		s->state = STOPPING;
		s->next = now + STOP_WAIT;
	} else if (s->state == WAITING) {
		s->state = DOWN;
		s->since = now;
	}
}

/* Restart s (or start it): stopped, then started as soon as it is down. */
static void restart(struct svc *s, uint64_t now)
{
	s->wanted = true;
	s->fails = 0;
	if (s->state == RUNNING) {
		kill(-s->pid, SIGTERM);
		s->state = STOPPING;
		s->next = now + STOP_WAIT;
	} else if (s->state == DOWN || s->state == WAITING) {
		s->state = WAITING;
		s->next = now;
		strcpy(s->why, "to start");
	}
}

static void describe(int status, char *buf, size_t len)
{
	if (WIFSIGNALED(status))
		snprintf(buf, len, "was killed by signal %d (%s)%s", WTERMSIG(status),
			 strsignal(WTERMSIG(status)), WCOREDUMP(status) ? ", its core dumped" : "");
	else
		snprintf(buf, len, "exited with status %d", WEXITSTATUS(status));
}

/* Does any service run (a child of ours to wait for)?  With lock held. */
static bool any_running(void)
{
	for (int i = 0; i < MAX_SVCS; i++)
		if (svcs[i].used && (svcs[i].state == RUNNING || svcs[i].state == STOPPING))
			return true;
	return false;
}

/* The reaper: each service that exits is down, or to start again. */
static void *reap(void *arg)
{
	(void)arg;
	for (;;) {
		int status;
		pid_t pid = waitpid(-1, &status, 0);
		pthread_mutex_lock(&lock);
		if (pid < 0) {
			while (!any_running())
				pthread_cond_wait(&started, &lock);     /* (no children yet) */
			pthread_mutex_unlock(&lock);
			continue;
		}
		uint64_t now = sys_clock();
		for (int i = 0; i < MAX_SVCS; i++) {
			struct svc *s = &svcs[i];
			if (!s->used || s->pid != pid || (s->state != RUNNING && s->state != STOPPING))
				continue;
			char how[96];
			describe(status, how, sizeof(how));
			kill(-pid, SIGTERM);    /* (what it started that is left) */
			s->pid = 0;
			sys_handle_close(s->proc);
			s->status = status;
			save_pids();
			if (!s->wanted) {
				s->state = DOWN;
				s->since = now;
				break;
			}
			if (s->state == STOPPING) {     /* (restarted: back at once) */
				s->state = WAITING;
				s->next = now;
				strcpy(s->why, "to start");
				break;
			}
			s->fails = now - s->since < QUICK ? s->fails + 1 : 0;
			uint64_t delay = FIRST_DELAY;
			for (int f = 1; f < s->fails && delay < MAX_DELAY; f++)
				delay *= 2;
			if (delay > MAX_DELAY)
				delay = MAX_DELAY;
			s->state = WAITING;
			s->next = now + delay;
			s->restarts++;
			snprintf(s->why, sizeof(s->why), "to start again");
			syslog(LOG_WARNING, "%s %s; starting it again in %llu s", s->name, how,
			       (unsigned long long)(delay / SEC));
			break;
		}
		pthread_mutex_unlock(&lock);
		ipc_notify(ep, 1);          /* (the main thread: tick) */
	}
	return NULL;
}

/* The server's tick: start what is due, kill what would not stop. */
static uint64_t tick(uint64_t now)
{
	uint64_t next = 0;
	bool up = false;

	pthread_mutex_lock(&lock);
	for (int i = 0; i < MAX_SVCS; i++) {
		struct svc *s = &svcs[i];
		if (!s->used)
			continue;
		if (terminated && s->wanted)
			stop(s, now);
		if (s->state == WAITING && s->wanted && !terminated && now >= s->next)
			start(s, now);
		else if (s->state == STOPPING && now >= s->next) {
			syslog(LOG_WARNING, "%s did not stop: killing it", s->name);
			kill(-s->pid, SIGKILL);
			s->next = now + STOP_WAIT;
		}
		if (s->gone && s->state == DOWN)
			s->used = false;
		if (s->used && (s->state == WAITING || s->state == STOPPING) &&
		    (!next || s->next < next))
			next = s->next;
		up |= s->used && (s->state == RUNNING || s->state == STOPPING);
	}
	pthread_mutex_unlock(&lock);
	if (terminated && !up && shutdown_token) {
		server_reply(shutdown_token, 0, NULL, 0);
		shutdown_token = 0;
	}
	if (sigterm && !up)
		exit(0);
	return next;
}

/* ------------------------------------------------------------- svc(8) */

static char out[16 * 1024];
static size_t outlen;

static void say(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(out + outlen, sizeof(out) - outlen, fmt, ap);
	va_end(ap);
	if (n > 0)
		outlen = outlen + n < sizeof(out) ? outlen + n : sizeof(out) - 1;
}

static void span(uint64_t ns, char *buf, size_t len)
{
	unsigned long long s = ns / SEC;
	if (s < 120)
		snprintf(buf, len, "%llus", s);
	else if (s < 2 * 3600)
		snprintf(buf, len, "%llum", s / 60);
	else if (s < 2 * 86400)
		snprintf(buf, len, "%lluh", s / 3600);
	else
		snprintf(buf, len, "%llud", s / 86400);
}

static void status_line(const struct svc *s, uint64_t now)
{
	char t[32], how[96] = "";
	if (s->status >= 0)
		describe(s->status, how, sizeof(how));
	switch (s->state) {
	case RUNNING:
		span(now - s->since, t, sizeof(t));
		say("%-16s running   pid %-6d %6s", s->name, (int)s->pid, t);
		break;
	case STOPPING:
		say("%-16s stopping  pid %-6d", s->name, (int)s->pid);
		break;
	case WAITING:
		span(s->next > now ? s->next - now : 0, t, sizeof(t));
		say("%-16s waiting   %s, in %s", s->name, s->why, t);
		break;
	case DOWN:
		say("%-16s stopped", s->name);
		break;
	}
	if (s->restarts)
		say(", %d restart%s", s->restarts, s->restarts == 1 ? "" : "s");
	if (s->state != RUNNING && *how)
		say("; it %s", how);
	say("\n");
}

static struct svc *find(const char *name)
{
	for (int i = 0; i < MAX_SVCS; i++)
		if (svcs[i].used && !svcs[i].gone && strcmp(svcs[i].name, name) == 0)
			return &svcs[i];
	return NULL;
}

/* Read the file again: start the new, stop the gone, restart the changed. */
static long reload(uint64_t now)
{
	static struct svc conf[MAX_SVCS];
	int n = read_conf(conf);

	if (n < 0)
		return -EIO;
	for (int i = 0; i < MAX_SVCS; i++) {
		struct svc *s = &svcs[i];
		int j;
		if (!s->used || s->gone)
			continue;
		for (j = 0; j < n && strcmp(conf[j].name, s->name); j++)
			;
		if (j == n) {
			say("%s: stopped (gone from %s)\n", s->name, CONF);
			stop(s, now);
			s->gone = true;
			continue;
		}
		if (!same(s, &conf[j])) {
			say("%s: restarted (changed)\n", s->name);
			strcpy(s->user, conf[j].user);
			strcpy(s->needs, conf[j].needs);
			strcpy(s->cmd, conf[j].cmd);
			if (s->wanted)
				restart(s, now);
		}
		conf[j].used = false;           /* (had already) */
	}
	for (int j = 0; j < n; j++) {
		int i;
		if (!conf[j].used)
			continue;
		for (i = 0; i < MAX_SVCS && svcs[i].used; i++)
			;
		if (i == MAX_SVCS)
			return -ENOSPC;
		svcs[i] = conf[j];
		svcs[i].next = now;
		say("%s: started\n", conf[j].name);
	}
	return 0;
}

static long request(struct ipc_msg *req, void *data, struct ipc_msg *reply)
{
	char *name = data;
	struct cred cr;
	long r = 0;

	if (IPC_LABEL(req->tag) == IPC_LABEL_NOTIFY)
		return 0;               /* (the reaper: tick follows) */
	name[req->rlen] = '\0';
	if (IPC_LABEL(req->tag) != SVC_STATUS &&
	    (sys_ipc_cred(req->token, &cr) < 0 || !cred_is_root(&cr)))
		return -EPERM;
	uint64_t now = sys_clock();
	outlen = 0;
	out[0] = '\0';
	pthread_mutex_lock(&lock);
	struct svc *s = *name ? find(name) : NULL;
	switch (IPC_LABEL(req->tag)) {
	case SVC_STATUS:
		if (*name && !s)
			r = -ESRCH;
		for (int i = 0; i < MAX_SVCS && r == 0; i++)
			if (svcs[i].used && !svcs[i].gone && (!s || s == &svcs[i]))
				status_line(&svcs[i], now);
		break;
	case SVC_START:
		if (!s)
			r = -ESRCH;
		else if (s->state == DOWN) {
			s->wanted = true;
			s->state = WAITING;
			s->next = now;
			s->fails = 0;
			say("%s: started\n", s->name);
		} else {
			s->wanted = true;
			say("%s: running already\n", s->name);
		}
		break;
	case SVC_STOP:
	case SVC_RESTART:
		if (!s) {
			r = -ESRCH;
			break;
		}
		if (IPC_LABEL(req->tag) == SVC_STOP) {
			say("%s: %s\n", s->name, s->state == DOWN ? "stopped already" : "stopped");
			stop(s, now);
			break;
		}
		say("%s: restarted\n", s->name);
		restart(s, now);
		break;
	case SVC_RELOAD:
		r = terminated ? -ESHUTDOWN : reload(now);
		break;
	case SVC_SHUTDOWN:
		/* (Stopped by tick: it answers once they all are.) */
		terminated = 1;
		if (shutdown_token)
			r = -EBUSY;
		else
			shutdown_token = req->token, r = SERVER_DEFER;
		break;
	default:
		r = -ENOSYS;
	}
	pthread_mutex_unlock(&lock);
	reply->sbuf = out;
	reply->slen = outlen;
	return r;
}

static void on_term(int sig)
{
	(void)sig;
	terminated = sigterm = 1;
	ipc_notify(ep, 2);
}

int main(void)
{
	static char buf[256];
	pthread_t t;

	openlog("svcd", 0, LOG_DAEMON);
	signal(SIGPIPE, SIG_IGN);
	ep = sys_endpoint_create();
	stop_orphans();
	int n = read_conf(svcs);
	if (ep < 0 || pthread_create(&t, NULL, reap, NULL) != 0)
		return 1;
	for (int i = 0; i < n; i++)
		svcs[i].next = 0;
	signal(SIGTERM, on_term);
	if (server_announce(ep) < 0)
		return 1;
	server_run_timer(ep, buf, sizeof(buf) - 1, request, tick);
}
