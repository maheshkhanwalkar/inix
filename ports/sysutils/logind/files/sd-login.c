/*
 * sd-login (<systemd/sd-login.h>), from what Inix's logind writes, as
 * systemd's reads what its logind writes: a file of KEY=value lines for
 * each session (/var/run/systemd/sessions/<id>), each user with
 * sessions (users/<uid>) and the seat (seats/seat0).  A process's
 * session is the one it leads, or the one the nearest parent leading
 * one leads (from /proc/<pid>/status's ppid lines): as systemd's
 * control groups say, for a session's processes.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <poll.h>
#include "sd-login.h"

#define STATE_DIR       "/var/run/systemd"
#define MONITOR_NS      100000000       /* how often a monitor wakes */

/* KEY's value in the file at path, in *value (malloc'd): 0, or -errno (-ENODATA: no such key). */
static int get(const char *path, const char *key, char **value)
{
	FILE *f = fopen(path, "re");
	char line[1024];
	size_t n = strlen(key);
	int r = -ENODATA;

	if (!f)
		return errno == ENOENT ? -ENXIO : -errno;
	while (r == -ENODATA && fgets(line, sizeof(line), f)) {
		if (strncmp(line, key, n) != 0 || line[n] != '=')
			continue;
		line[strcspn(line, "\n")] = '\0';
		r = (*value = strdup(line + n + 1)) ? 0 : -ENOMEM;
	}
	fclose(f);
	return r;
}

static int session_get(const char *session, const char *key, char **value)
{
	char path[256];
	if (!session)
		return -EINVAL;
	if (!*session || strchr(session, '/'))
		return -ENXIO;
	snprintf(path, sizeof(path), STATE_DIR "/sessions/%s", session);
	return get(path, key, value);
}

/* KEY's value, which must not be empty: 0, or -errno (-ENODATA: none). */
static int session_string(const char *session, const char *key, char **out)
{
	char *v;
	int r = session_get(session, key, &v);
	if (r < 0)
		return r;
	if (!*v) {
		free(v);
		return -ENODATA;
	}
	if (out)
		*out = v;
	else
		free(v);
	return 0;
}

static int session_number(const char *session, const char *key, long *n)
{
	char *v;
	int r = session_string(session, key, &v);
	if (r < 0)
		return r;
	*n = strtol(v, NULL, 10);
	free(v);
	return 0;
}

/* The words of a space-separated list, as a NULL-terminated array; how many. */
static int split(const char *text, char ***out)
{
	char *copy = strdup(text), *save, *w;
	char **a = calloc(strlen(text) / 2 + 2, sizeof(*a));
	int n = 0;

	if (!copy || !a) {
		free(copy);
		free(a);
		return -ENOMEM;
	}
	for (w = strtok_r(copy, " ", &save); w; w = strtok_r(NULL, " ", &save))
		if (!(a[n++] = strdup(w)))
			return -ENOMEM;
	free(copy);
	if (out)
		*out = a;
	else {
		for (int i = 0; i < n; i++)
			free(a[i]);
		free(a);
	}
	return n;
}

/* A list from a state file, as split's. */
static int list(const char *path, const char *key, char ***out)
{
	char *v;
	int r = get(path, key, &v);
	if (r == -ENXIO || r == -ENODATA) {
		if (out && !(*out = calloc(1, sizeof(char *))))
			return -ENOMEM;
		return 0;
	}
	if (r < 0)
		return r;
	r = split(v, out);
	free(v);
	return r;
}

/* ------------------------------------------------------------ processes */

static pid_t parent(pid_t pid)
{
	char path[64], line[128];
	pid_t ppid = 0;
	snprintf(path, sizeof(path), "/proc/%d/status", (int)pid);
	FILE *f = fopen(path, "re");
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f))
		if (strncmp(line, "ppid ", 5) == 0)
			ppid = atoi(line + 5);
	fclose(f);
	return ppid;
}

int sd_pid_get_session(pid_t pid, char **session)
{
	char **all;
	int n = sd_get_sessions(&all), r = -ENODATA;

	if (n < 0)
		return n;
	if (pid == 0)
		pid = getpid();
	for (int depth = 0; r == -ENODATA && pid > 1 && depth < 64; depth++) {
		for (int i = 0; i < n && r == -ENODATA; i++) {
			long leader;
			if (session_number(all[i], "LEADER", &leader) == 0 && leader == pid) {
				r = 0;
				if (session && !(*session = strdup(all[i])))
					r = -ENOMEM;
			}
		}
		if (r == -ENODATA && (pid = parent(pid)) < 0)
			r = -ESRCH;
	}
	for (int i = 0; i < n; i++)
		free(all[i]);
	free(all);
	return r;
}

int sd_pid_get_owner_uid(pid_t pid, uid_t *uid)
{
	char *s;
	int r = sd_pid_get_session(pid, &s);
	if (r < 0)
		return r;
	r = sd_session_get_uid(s, uid);
	free(s);
	return r;
}

/* No process is in a unit of systemd's: there is none. */
int sd_pid_get_user_unit(pid_t pid, char **unit)
{
	(void)pid;
	(void)unit;
	return -ENODATA;
}

int sd_peer_get_session(int fd, char **session)
{
	struct ucred cr;
	socklen_t len = sizeof(cr);
	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &len) < 0)
		return -errno;
	return sd_pid_get_session(cr.pid, session);
}

int sd_pidfd_get_session(int pidfd, char **session)
{
	(void)pidfd;
	(void)session;
	return -EOPNOTSUPP;     /* (Inix has no pidfds) */
}

/* ---------------------------------------------------------------- users */

static int user_get(uid_t uid, const char *key, char **value)
{
	char path[128];
	snprintf(path, sizeof(path), STATE_DIR "/users/%u", (unsigned)uid);
	return get(path, key, value);
}

int sd_uid_get_state(uid_t uid, char **state)
{
	int r = user_get(uid, "STATE", state);
	if (r == -ENXIO)
		return (*state = strdup("offline")) ? 0 : -ENOMEM;
	return r;
}

int sd_uid_get_display(uid_t uid, char **session)
{
	char *v;
	int r = user_get(uid, "DISPLAY", &v);
	if (r == -ENXIO)
		return -ENODATA;
	if (r < 0)
		return r;
	if (!*v) {
		free(v);
		return -ENODATA;
	}
	*session = v;
	return 0;
}

int sd_uid_get_sessions(uid_t uid, int require_active, char ***sessions)
{
	char path[128];
	snprintf(path, sizeof(path), STATE_DIR "/users/%u", (unsigned)uid);
	return list(path, require_active ? "ACTIVE_SESSIONS" : "SESSIONS", sessions);
}

int sd_uid_get_seats(uid_t uid, int require_active, char ***seats)
{
	int r = sd_uid_is_on_seat(uid, require_active, "seat0");
	if (r < 0)
		return r;
	return split(r ? "seat0" : "", seats);
}

int sd_uid_is_on_seat(uid_t uid, int require_active, const char *seat)
{
	char **s;
	int n = sd_seat_get_sessions(seat, &s, NULL, NULL), on = 0;
	if (n < 0)
		return n;
	for (int i = 0; i < n; i++) {
		uid_t u;
		if (!on && sd_session_get_uid(s[i], &u) == 0 && u == uid &&
		    (!require_active || sd_session_is_active(s[i]) > 0))
			on = 1;
		free(s[i]);
	}
	free(s);
	return on;
}

/* ------------------------------------------------------------- sessions */

int sd_session_is_active(const char *session)
{
	long n;
	int r = session_number(session, "ACTIVE", &n);
	return r < 0 ? r : n != 0;
}

int sd_session_is_remote(const char *session)
{
	long n;
	int r = session_number(session, "REMOTE", &n);
	return r < 0 ? r : n != 0;
}

int sd_session_get_state(const char *session, char **state)
{
	return session_string(session, "STATE", state);
}

int sd_session_get_uid(const char *session, uid_t *uid)
{
	long n;
	int r = session_number(session, "UID", &n);
	if (r == 0)
		*uid = (uid_t)n;
	return r;
}

int sd_session_get_username(const char *session, char **username)
{
	return session_string(session, "USER", username);
}

int sd_session_get_seat(const char *session, char **seat)
{
	return session_string(session, "SEAT", seat);
}

int sd_session_get_service(const char *session, char **service)
{
	return session_string(session, "SERVICE", service);
}

int sd_session_get_type(const char *session, char **type)
{
	return session_string(session, "TYPE", type);
}

int sd_session_get_class(const char *session, char **clazz)
{
	return session_string(session, "CLASS", clazz);
}

int sd_session_get_desktop(const char *session, char **desktop)
{
	return session_string(session, "DESKTOP", desktop);
}

int sd_session_get_display(const char *session, char **display)
{
	return session_string(session, "DISPLAY", display);
}

int sd_session_get_tty(const char *session, char **tty)
{
	return session_string(session, "TTY", tty);
}

int sd_session_get_vt(const char *session, unsigned *vtnr)
{
	long n;
	int r = session_number(session, "VTNR", &n);
	if (r == 0 && n <= 0)
		r = -ENODATA;
	if (r == 0)
		*vtnr = (unsigned)n;
	return r;
}

int sd_session_get_leader(const char *session, pid_t *leader)
{
	long n;
	int r = session_number(session, "LEADER", &n);
	if (r == 0)
		*leader = (pid_t)n;
	return r;
}

int sd_session_get_remote_user(const char *session, char **remote_user)
{
	return session_string(session, "REMOTE_USER", remote_user);
}

int sd_session_get_remote_host(const char *session, char **remote_host)
{
	return session_string(session, "REMOTE_HOST", remote_host);
}

/* ---------------------------------------------------------------- seats */

static int seat_get(const char *seat, const char *key, char **value)
{
	if (seat && *seat && strcmp(seat, "seat0") != 0)
		return -ENXIO;
	return get(STATE_DIR "/seats/seat0", key, value);
}

int sd_seat_get_active(const char *seat, char **session, uid_t *uid)
{
	char *v;
	int r = seat_get(seat, "ACTIVE", &v);
	if (r < 0)
		return r;
	if (!*v) {
		free(v);
		return -ENODATA;
	}
	if (uid && (r = sd_session_get_uid(v, uid)) < 0) {
		free(v);
		return r;
	}
	if (session)
		*session = v;
	else
		free(v);
	return 0;
}

int sd_seat_get_sessions(const char *seat, char ***sessions, uid_t **uids, unsigned *n_uids)
{
	char **s;
	if (seat && *seat && strcmp(seat, "seat0") != 0)
		return -ENXIO;
	int n = list(STATE_DIR "/seats/seat0", "SESSIONS", &s);
	if (n < 0)
		return n;
	if (uids) {
		*uids = calloc(n + 1, sizeof(uid_t));
		for (int i = 0; i < n && *uids; i++)
			sd_session_get_uid(s[i], &(*uids)[i]);
	}
	if (n_uids)
		*n_uids = n;
	if (sessions) {
		*sessions = s;
	} else {
		for (int i = 0; i < n; i++)
			free(s[i]);
		free(s);
	}
	return n;
}

static int seat_bool(const char *seat, const char *key)
{
	char *v;
	int r = seat_get(seat, key, &v);
	if (r < 0)
		return r;
	r = strcmp(v, "1") == 0;
	free(v);
	return r;
}

int sd_seat_can_multi_session(const char *seat)
{
	return seat_bool(seat, "CAN_MULTI_SESSION");
}

int sd_seat_can_tty(const char *seat)
{
	return seat_bool(seat, "CAN_TTY");
}

int sd_seat_can_graphical(const char *seat)
{
	return seat_bool(seat, "CAN_GRAPHICAL");
}

/* -------------------------------------------------------------- all of them */

int sd_get_seats(char ***seats)
{
	return access(STATE_DIR "/seats/seat0", F_OK) == 0 ? split("seat0", seats) : split("", seats);
}

int sd_get_sessions(char ***sessions)
{
	return list(STATE_DIR "/seats/seat0", "SESSIONS", sessions);
}

int sd_get_uids(uid_t **users)
{
	char *v;
	char **words;
	int r = get(STATE_DIR "/seats/seat0", "UIDS", &v), n;
	if (r == -ENXIO || r == -ENODATA)
		v = strdup("");
	else if (r < 0)
		return r;
	n = split(v, &words);
	free(v);
	if (n < 0)
		return n;
	if (users && !(*users = calloc(n + 1, sizeof(uid_t))))
		n = -ENOMEM;
	for (int i = 0; i < (n < 0 ? 0 : n); i++) {
		if (users)
			(*users)[i] = (uid_t)strtoul(words[i], NULL, 10);
		free(words[i]);
	}
	free(words);
	return n;
}

/* ------------------------------------------------------------- monitors */

struct sd_login_monitor {
	int fd;                         /* a timerfd */
};

int sd_login_monitor_new(const char *category, sd_login_monitor **ret)
{
	struct itimerspec every = { { 0, MONITOR_NS }, { 0, MONITOR_NS } };
	sd_login_monitor *m;

	(void)category;
	if (!ret)
		return -EINVAL;
	if (!(m = malloc(sizeof(*m))))
		return -ENOMEM;
	if ((m->fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC)) < 0 ||
	    timerfd_settime(m->fd, 0, &every, NULL) < 0) {
		int e = errno;
		if (m->fd >= 0)
			close(m->fd);
		free(m);
		return -e;
	}
	*ret = m;
	return 0;
}

sd_login_monitor *sd_login_monitor_unref(sd_login_monitor *m)
{
	if (m) {
		close(m->fd);
		free(m);
	}
	return NULL;
}

int sd_login_monitor_flush(sd_login_monitor *m)
{
	unsigned long long n;
	if (!m)
		return -EINVAL;
	if (read(m->fd, &n, sizeof(n)) < 0 && errno != EAGAIN)
		return -errno;
	return 0;
}

int sd_login_monitor_get_fd(sd_login_monitor *m)
{
	return m ? m->fd : -EINVAL;
}

int sd_login_monitor_get_events(sd_login_monitor *m)
{
	return m ? POLLIN : -EINVAL;
}

int sd_login_monitor_get_timeout(sd_login_monitor *m, unsigned long long *timeout_usec)
{
	if (!m)
		return -EINVAL;
	if (timeout_usec)
		*timeout_usec = (unsigned long long)-1;
	return 0;
}
