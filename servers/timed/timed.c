/*
 * timed: the time server.
 *
 * The one process that may change the time of day: init starts it with
 * that right (SPAWN_CLOCK), and the kernel keeps the clock as we tell
 * it (<inix/sys/clock.h>).  Everyone else asks us, at /srv/time (TIME_*
 * in <inix/proto.h>): clock_settime and adjtime in the C library, so
 * date(1), and ntpdate(8).  Changes are the machine's root's to ask for.
 *
 * We also keep the clock right by NTP, as a simple client (sntp.c):
 * the servers of /etc/timed.conf are asked in turn until one answers,
 * every 64 s at first, then less and less often, up to every 17 min.
 * An offset of more than 128 ms is stepped, as ntpd steps it; a smaller
 * one is slewed.  Once a server has answered, the kernel is told that
 * the clock is synchronized, which has it write the time to the
 * hardware clock every half hour; that ends after a day without an
 * answer, or when the time is set by hand.  The file is read again each
 * time, so a change to it needs no signal.
 *
 * Asking takes time (a name to look up, a server slow to answer), so
 * the polling has a thread of its own, and so has each TIME_SYNC: the
 * requests that only change the clock are never kept waiting.  The lock
 * keeps one change of the clock, and its record, from crossing another.
 */
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include <inix/thread.h>
#include "timed.h"

#define CONF            "/etc/timed.conf"
#define MAX_SERVERS     8
#define NS              1000000000ll
#define STEP_NS         (NS / 8)        /* step offsets over 128 ms (ntpd's) */
#define POLL_MIN        64              /* seconds between polls: at first, */
#define POLL_MAX        1024            /* ... at most */
#define RETRY_MIN       16              /* ... after no answer, at first */
#define SYNC_LOST_NS    (86400 * NS)    /* unsynchronized after a day of no answer */

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct time_status last;         /* the last synchronization (under lock) */

/* The servers of the configuration file; how many. */
static int read_conf(char servers[][TIME_SERVER_MAX])
{
	FILE *f = fopen(CONF, "r");
	char line[512], name[TIME_SERVER_MAX];
	int n = 0;

	if (!f)
		return 0;
	while (n < MAX_SERVERS && fgets(line, sizeof(line), f))
		if (sscanf(line, " server %255s", name) == 1 && name[0] != '#')
			strcpy(servers[n++], name);
	fclose(f);
	return n;
}

/* Step by d (under lock): what was being slewed is part of d. */
static long step(int64_t d)
{
	sys_clock_adjust(CLOCK_SLEW, 0, NULL);
	return sys_clock_adjust(CLOCK_STEP, d, NULL);
}

/*
 * Ask server and, unless TIME_QUERY, set the clock by it: st says how
 * it went.  Returns 0 or -errno.
 */
static long sync_with(const char *server, unsigned flags, struct time_status *st)
{
	struct sntp_result r;
	long e = sntp_query(server, &r);

	memset(st, 0, sizeof(*st));
	snprintf(st->server, sizeof(st->server), "%s", server);
	if (e < 0)
		return e;
	st->offset = r.offset;
	st->delay = r.delay;
	st->stratum = r.stratum;
	st->when = r.when;
	if (flags & TIME_QUERY)
		return 0;

	pthread_mutex_lock(&lock);
	bool big = r.offset > STEP_NS || r.offset < -STEP_NS;
	if ((flags & TIME_FORCE_STEP) || big) {
		e = step(r.offset);
		st->action = CLOCK_STEP;
	} else {
		e = sys_clock_adjust(CLOCK_SLEW, r.offset, NULL);
		st->action = CLOCK_SLEW;
	}
	if (e == 0) {
		sys_clock_adjust(CLOCK_SYNCED, 1, NULL);
		last = *st;
	}
	pthread_mutex_unlock(&lock);
	return e;
}

/* Keep the clock by the configured servers. */
static void poller(void *arg)
{
	char servers[MAX_SERVERS][TIME_SERVER_MAX];
	unsigned interval = POLL_MIN, retry = RETRY_MIN;
	struct time_status st;
	(void)arg;

	for (;;) {
		int n = read_conf(servers), i;
		for (i = 0; i < n; i++)
			if (sync_with(servers[i], 0, &st) == 0)
				break;
		unsigned wait;
		if (i < n) {
			/* After a step, see soon that it held; else ask less often. */
			interval = st.action == CLOCK_STEP ? POLL_MIN :
				   interval * 2 > POLL_MAX ? POLL_MAX : interval * 2;
			retry = RETRY_MIN;
			wait = interval;
		} else {
			wait = n ? retry : POLL_MIN;
			retry = retry * 2 > POLL_MAX ? POLL_MAX : retry * 2;
		}

		pthread_mutex_lock(&lock);
		if (last.when && sys_realtime() - last.when > SYNC_LOST_NS) {
			sys_clock_adjust(CLOCK_SYNCED, 0, NULL);
			last.when = 0;
		}
		pthread_mutex_unlock(&lock);
		sleep(wait);
	}
}

/* A TIME_SYNC put aside: its own thread asks, and answers. */
struct sync_req {
	uint64_t token;
	unsigned flags;
	char server[TIME_SERVER_MAX];
};

static void sync_thread(void *arg)
{
	struct sync_req *q = arg;
	struct time_status st;
	long e = sync_with(q->server, q->flags, &st);
	server_reply(q->token, e, &st, sizeof(st));
	free(q);
}

static long request(struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	struct cred cr;
	struct clock_state cs;
	long r;

	if (req->tag & IPC_TAG_HANDLE)
		return -EINVAL;
	if (sys_ipc_cred(req->token, &cr) < 0)
		return -ESRCH;
	unsigned label = IPC_LABEL(req->tag);
	bool changes = label == TIME_SET || label == TIME_ADJUST ||
		       (label == TIME_SYNC && !(req->w[0] & TIME_QUERY));
	if (changes && !cred_is_root(&cr))
		return -EPERM;

	switch (label) {
	case TIME_SET:
	case TIME_ADJUST:
		/* By hand: no longer the reference's time. */
		pthread_mutex_lock(&lock);
		if (label == TIME_SET)
			r = step((int64_t)req->w[0] - sys_realtime());
		else if (req->w[1] == CLOCK_STEP)
			r = step((int64_t)req->w[0]);
		else if (req->w[1] == CLOCK_SLEW)
			r = sys_clock_adjust(CLOCK_SLEW, (int64_t)req->w[0], &cs);
		else
			r = -EINVAL;
		if (r == 0) {
			sys_clock_adjust(CLOCK_SYNCED, 0, NULL);
			last.when = 0;
			if (req->w[1] == CLOCK_SLEW && label == TIME_ADJUST)
				reply->w[1] = (uint64_t)cs.slew_was;
		}
		pthread_mutex_unlock(&lock);
		return r;

	case TIME_SYNC: {
		if (req->rlen == 0 || req->rlen >= TIME_SERVER_MAX)
			return -EINVAL;
		struct sync_req *q = malloc(sizeof(*q));
		if (!q)
			return -ENOMEM;
		q->token = req->token;
		q->flags = req->w[0];
		memcpy(q->server, buf, req->rlen);
		q->server[req->rlen] = '\0';
		if (thread_create(sync_thread, q, 0) < 0) {
			free(q);
			return -EAGAIN;
		}
		return SERVER_DEFER;
	}

	case TIME_STATUS: {
		struct time_status st;
		pthread_mutex_lock(&lock);
		st = last;
		pthread_mutex_unlock(&lock);
		sys_clock_adjust(0, 0, &cs);
		st.realtime = cs.realtime;
		st.slew_left = cs.slew_left;
		st.flags = cs.flags;
		memcpy(buf, &st, sizeof(st));   /* (sent after we return) */
		reply->sbuf = buf;
		reply->slen = sizeof(st);
		return 0;
	}

	default:
		return -ENOSYS;
	}
}

int main(void)
{
	static char buf[TIME_SERVER_MAX + sizeof(struct time_status)];
	int ep = sys_endpoint_create();

	openlog(NULL, 0, LOG_DAEMON);
	if (ep < 0 || server_announce(ep) < 0)
		return 1;
	/* If inet dies under a query, the query fails; the next has the new one. */
	signal(SIGPIPE, SIG_IGN);
	if (thread_create(poller, NULL, 0) < 0)
		syslog(LOG_ERR, "no thread to keep the clock by NTP");
	server_run(ep, buf, TIME_SERVER_MAX, request);
}
