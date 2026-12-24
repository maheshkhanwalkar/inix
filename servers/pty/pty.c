/*
 * pty: pseudo-terminals.
 *
 * A pty is a terminal whose other side is a program: the program holds
 * the master, and what it writes there is typed on the terminal, the
 * slave, where a shell reads it; what the shell writes is read from the
 * master.  The slave has the line discipline (libtty,
 * <inix/ldisc.h>), as the console's terminals do.
 *
 * Anyone may open one (PTY_OPEN, on the service handle): a pty is
 * reached only through its handles, so there are no names to protect.
 * The slave comes from the master (PTY_SLAVE).  Ends are badged
 * handles: 2n + 2 is pty n's master, 2n + 3 its slave, and the upper
 * half of the badge is the generation of slot n, so that a handle to a
 * pty that is gone never reaches the next one there.
 *
 * When the master is closed, or the process that opened it dies (which
 * closes nothing: the kernel tells us, sys_ipc_watch), the pty hangs
 * up: the slave's foreground gets SIGHUP, waiting reads end, and the
 * pty is gone (its slave handles answer EBADF from then on).  A slave
 * writer waits while the master has 64 KiB unread, so a busy program
 * goes at the terminal's pace.  The master reads an end of file once
 * every slave handle is closed.
 */
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <inix/ipc.h>
#include <inix/ldisc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>

#define MAX_PTYS        64      /* (one notification bit each) */
#define OUT_SIZE        IPC_MAX_BULK    /* holds any one write */

struct waiting {
	struct waiting *next;
	uint64_t token;
	size_t len;                     /* read: wanted; write: bytes in data */
	char data[];
};

struct pty {
	bool used;
	uint32_t gen;                   /* of the slot: one more for each pty */
	int masters, slaves;            /* open references to each end */
	bool slave_made;                /* (before, no slaves is no end of file) */
	int owner;                      /* the master's opener (watched), 0: closed it */
	uint32_t charged;               /* its opener's (<inix/server.h>, shares) */
	struct ldisc ld;                /* the slave */
	char *out;                      /* what the slave wrote: a ring buffer */
	size_t head, tail;              /* write at head, read at tail */
	struct waiting *rq, *wq;        /* master readers, slave writers */
	struct watchers mwatch;         /* the master's pollers */
};

static struct pty ptys[MAX_PTYS];
static int endpoint;

static size_t used(const struct pty *p) { return p->head - p->tail; }

static uint64_t end_badge(int id, bool slave)
{
	return 2 + 2 * id + slave + ((uint64_t)ptys[id].gen << 32);
}

static void enqueue(struct waiting **q, struct waiting *w)
{
	w->next = NULL;
	while (*q)
		q = &(*q)->next;
	*q = w;
}

static long reply(uint64_t token, long result, const void *data, size_t len)
{
	struct ipc_msg m = { .w = { result }, .sbuf = data, .slen = len };
	return ipc_reply(token, &m);
}

/* Is the caller still waiting for this answer? */
static bool alive(uint64_t token)
{
	struct cred cr;
	return sys_ipc_cred(token, &cr) >= 0;
}

static unsigned master_ready(const struct pty *p)
{
	bool eof = p->slave_made && p->slaves == 0;
	return EPOLLOUT | (used(p) && !p->rq ? EPOLLIN : 0) | (eof ? EPOLLHUP : 0);
}

/* For the slave's output (and echo): as much as there is room for. */
static void put(struct pty *p, const char *s, size_t len)
{
	for (size_t i = 0; i < len && used(p) < OUT_SIZE; i++)
		p->out[p->head++ % OUT_SIZE] = s[i];
}

static void echo(struct ldisc *ld, const char *s, size_t len)
{
	put(ld->arg, s, len);
}

static void free_pty(struct pty *p)
{
	for (struct waiting *w = p->rq, *next; w; w = next) {
		next = w->next;
		reply(w->token, 0, NULL, 0);
		free(w);
	}
	for (struct waiting *w = p->wq, *next; w; w = next) {
		next = w->next;
		reply(w->token, -EIO, NULL, 0);
		free(w);
	}
	server_unwatch(&p->mwatch);
	server_unwatch(&p->ld.watchers);
	free(p->out);
	*p = (struct pty){ .gen = p->gen };
}

/* Answer whatever waiting requests can be answered now. */
static void progress(struct pty *p)
{
	static char buf[OUT_SIZE];
	bool moved;

	if (!p->used)
		return;
	do {
		moved = false;
		/* Master readers: what the slave wrote, or the end once it is closed. */
		while (p->rq && (used(p) > 0 || (p->slave_made && p->slaves == 0))) {
			struct waiting *w = p->rq;
			size_t n = used(p) < w->len ? used(p) : w->len;
			for (size_t i = 0; i < n; i++)
				buf[i] = p->out[(p->tail + i) % OUT_SIZE];
			if (reply(w->token, n, buf, n) == 0) {
				p->tail += n;
				moved |= n > 0;
			}
			p->rq = w->next;
			free(w);
		}
		/* Slave writers: whole writes, as room is made. */
		while (p->wq && OUT_SIZE - used(p) >= p->wq->len) {
			struct waiting *w = p->wq;
			if (alive(w->token)) {
				put(p, w->data, w->len);
				reply(w->token, w->len, NULL, 0);
				moved = true;
			}
			p->wq = w->next;
			free(w);
		}
	} while (moved);
	ldisc_serve(&p->ld);
	server_wake(&p->mwatch, master_ready(p));
}

/* The master is gone: hang up, and the pty with it. */
static void hang_up(struct pty *p)
{
	ldisc_hangup(&p->ld);
	free_pty(p);
}

static long open_pty(struct ipc_msg *req, struct ipc_msg *m)
{
	struct cred cr;
	int pid = sys_ipc_cred(req->token, &cr);
	if (pid < 0)
		return pid;
	int held = 0;
	for (int i = 0; i < MAX_PTYS; i++)
		held += ptys[i].used && ptys[i].charged == cr.charged;
	if (held >= SHARE(MAX_PTYS) && !cred_is_root(&cr))
		return -ENFILE;
	for (int i = 0; i < MAX_PTYS; i++) {
		struct pty *p = &ptys[i];
		if (p->used)
			continue;
		if (!(p->out = malloc(OUT_SIZE)))
			return -ENOMEM;
		p->gen++;
		int h = sys_handle_dup(endpoint, end_badge(i, false));
		long r = h < 0 ? h : sys_ipc_watch(req->token, endpoint, 1ull << i);
		if (r < 0) {
			if (h >= 0)
				sys_handle_close(h);
			free(p->out);
			p->out = NULL;
			return r;
		}
		p->used = true;
		p->masters = 1;
		p->owner = pid;
		p->charged = cr.charged;
		ldisc_init(&p->ld, echo, p, i, 80, 24);
		m->tag = IPC_TAG_HANDLE;
		m->w[1] = i;
		m->w[3] = h;
		return 0;
	}
	return -ENFILE;
}

/* Processes that opened masters have died: hang those up. */
static void owners_died(uint64_t bits)
{
	for (int i = 0; i < MAX_PTYS; i++) {
		struct pty *p = &ptys[i];
		if (!(bits & 1ull << i) || !p->used || !p->owner || sys_kill(p->owner, 0) != -ESRCH)
			continue;               /* (an old watch, or it lives) */
		p->owner = 0;
		if (--p->masters <= 0)
			hang_up(p);
	}
}

static long master_request(struct pty *p, int id, struct ipc_msg *req, const char *data,
			   struct ipc_msg *m)
{
	static struct io_stat st = { .mode = S_IFCHR | 0600, .blksize = OUT_SIZE };
	struct waiting *w;
	int h;

	switch (IPC_LABEL(req->tag)) {
	case FILE_READ:
		if ((req->w[2] & IO_NOWAIT) &&
		    (p->rq || (used(p) == 0 && !(p->slave_made && p->slaves == 0))))
			return -EAGAIN;
		if (!(w = malloc(sizeof(*w))))
			return -ENOMEM;
		w->token = req->token;
		w->len = req->w[1] < OUT_SIZE ? req->w[1] : OUT_SIZE;
		enqueue(&p->rq, w);
		return SERVER_DEFER;
	case FILE_WRITE:
		ldisc_input(&p->ld, data, req->rlen);
		return req->rlen;
	case FILE_POLL:
		return server_poll(&p->mwatch, req, master_ready(p));
	case FILE_STAT:
		m->sbuf = &st;
		m->slen = sizeof(st);
		return 0;
	case FILE_IOCTL:
		if (req->w[0] == IOCTL_TTY_SETSIZE) {
			if (req->w[1] < 1 || req->w[1] > 4096 || req->w[2] < 1 || req->w[2] > 4096)
				return -EINVAL;
			ldisc_resize(&p->ld, req->w[1], req->w[2]);
			return 0;
		}
		return ldisc_request(&p->ld, req, m);   /* (the size, the foreground) */
	case PTY_SLAVE:
		if ((h = sys_handle_dup(endpoint, end_badge(id, true))) < 0)
			return h;
		p->slaves++;
		p->slave_made = true;
		m->tag = IPC_TAG_HANDLE;
		m->w[3] = h;
		return 0;
	case FILE_DUP:
		p->masters++;
		return 0;
	case FILE_CLOSE: {
		struct cred cr;
		if (sys_ipc_cred(req->token, &cr) == p->owner)
			p->owner = 0;           /* (its death is no news now) */
		if (--p->masters <= 0)
			hang_up(p);
		return 0;
	}
	case FILE_SYNC:
		return 0;
	default:
		return -ENOSYS;
	}
}

static long slave_request(struct pty *p, struct ipc_msg *req, const char *data,
			  struct ipc_msg *m)
{
	struct waiting *w;
	size_t room = OUT_SIZE - used(p);

	switch (IPC_LABEL(req->tag)) {
	case FILE_WRITE:
		if (room >= req->rlen && !p->wq) {
			put(p, data, req->rlen);
			return req->rlen;
		}
		if (req->w[2] & IO_NOWAIT) {
			if (p->wq || room == 0)
				return -EAGAIN;
			put(p, data, room);     /* what fits */
			return room;
		}
		if (!(w = malloc(sizeof(*w) + req->rlen)))
			return -ENOMEM;
		w->token = req->token;
		w->len = req->rlen;
		memcpy(w->data, data, req->rlen);
		enqueue(&p->wq, w);
		return SERVER_DEFER;    /* (as the master reads) */
	case FILE_DUP:
		p->slaves++;
		return 0;
	case FILE_CLOSE:
		if (p->slaves > 0)
			p->slaves--;
		return 0;
	case FILE_SYNC:
		return 0;
	default:
		return ldisc_request(&p->ld, req, m);
	}
}

/* Badges: BADGE_SERVICE, or an end of a pty (see end_badge). */
static long request(struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	if (IPC_LABEL(req->tag) == IPC_LABEL_NOTIFY) {
		owners_died(req->w[0]);
		return 0;
	}
	if (req->badge == BADGE_SERVICE)
		return IPC_LABEL(req->tag) == PTY_OPEN ? open_pty(req, reply) : -ENOSYS;
	uint32_t low = req->badge;
	uint64_t id = (low - 2) / 2;
	bool slave = low & 1;
	if (low < 2 || id >= MAX_PTYS || !ptys[id].used || req->badge != end_badge(id, slave))
		return -EBADF;
	struct pty *p = &ptys[id];
	long r = slave ? slave_request(p, req, buf, reply)
		       : master_request(p, id, req, buf, reply);
	progress(p);
	return r;
}

int main(void)
{
	static char buf[IPC_MAX_BULK];

	endpoint = sys_endpoint_create();
	if (endpoint < 0 || server_announce(endpoint) < 0)
		return 1;
	server_run(endpoint, buf, sizeof(buf), request);
}
