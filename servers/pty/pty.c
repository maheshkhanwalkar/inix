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
 * The slave comes from the master (PTY_SLAVE).  The ends are handles to
 * a pty's slot (struct objs, <inix/server.h>): end 0 is the master, end
 * 1 the slave, each open while anyone holds a handle to it (the kernel
 * tells us when the last goes, closed or with its holder killed).
 *
 * When the master goes, the pty hangs up: the slave's foreground gets
 * SIGHUP, waiting reads end, and the pty is gone (its slave handles
 * answer EBADF from then on).  What the slave writes reaches the master
 * with its newlines made \r\n, unless a program turned that off (ONLCR,
 * <inix/ldisc.h>): a terminal emulator takes \n as only a line down.  A
 * slave writer waits while what it writes does not fit in what the
 * master has unread, so a busy program goes at the terminal's pace.  The
 * master reads an end of file once every slave handle is closed.  (A
 * slave shown at /dev/tty keeps nothing open: the VFS's handle is weak.)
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

#define MAX_PTYS        128
#define OUT_SIZE        (2 * IPC_MAX_BULK)      /* any one write, its \n made \r\n */

struct waiting {
	struct waiting *next;
	uint64_t token;
	size_t len;                     /* read: wanted; write: bytes in data */
	char data[];
};

enum { MASTER, SLAVE };

struct pty {
	bool slave;                     /* someone holds a handle to the slave */
	bool slave_made;                /* (before, no slave is no end of file) */
	uint32_t charged;               /* its opener's (<inix/server.h>, shares) */
	struct ldisc ld;                /* the slave */
	char *out;                      /* what the slave wrote: a ring buffer */
	size_t head, tail;              /* write at head, read at tail */
	struct waiting *rq, *wq;        /* master readers, slave writers */
	struct watchers mwatch;         /* the master's pollers */
};

static struct pty ptys[MAX_PTYS];
static struct objs objs;

static size_t used(const struct pty *p) { return p->head - p->tail; }

/* The master reads an end of file: every slave handle has gone. */
static bool at_end(const struct pty *p)
{
	return p->slave_made && !p->slave;
}

static unsigned master_ready(const struct pty *p)
{
	bool eof = at_end(p);
	return EPOLLOUT | (used(p) && !p->rq ? EPOLLIN : 0) | (eof ? EPOLLHUP : 0);
}

/* How much of the ring len bytes of the slave's output take. */
static size_t out_len(const struct pty *p, const char *s, size_t len)
{
	size_t n = len;
	if (p->ld.onlcr)
		for (size_t i = 0; i < len; i++)
			n += s[i] == '\n';
	return n;
}

/*
 * For the slave's output (and echo): as much as there is room for, each
 * \n as \r\n if so set.  The bytes of s taken.
 */
static size_t put(struct pty *p, const char *s, size_t len)
{
	size_t i;
	for (i = 0; i < len; i++) {
		bool crlf = s[i] == '\n' && p->ld.onlcr;
		if (OUT_SIZE - used(p) < 1u + crlf)
			break;
		if (crlf)
			p->out[p->head++ % OUT_SIZE] = '\r';
		p->out[p->head++ % OUT_SIZE] = s[i];
	}
	return i;
}

static void echo(struct ldisc *ld, const char *s, size_t len)
{
	put(ld->arg, s, len);
}

static void free_pty(struct pty *p)
{
	for (struct waiting *w = p->rq, *next; w; w = next) {
		next = w->next;
		server_reply(w->token, 0, NULL, 0);
		free(w);
	}
	for (struct waiting *w = p->wq, *next; w; w = next) {
		next = w->next;
		server_reply(w->token, -EIO, NULL, 0);
		free(w);
	}
	server_unwatch(&p->mwatch);
	server_unwatch(&p->ld.watchers);
	free(p->out);
	*p = (struct pty){ 0 };
	objs_free(&objs, p - ptys);
}

/* Answer whatever waiting requests can be answered now. */
static void progress(struct pty *p)
{
	static char buf[IPC_MAX_BULK];
	bool moved;

	if (!objs_used(&objs, p - ptys))
		return;
	do {
		moved = false;
		/* Master readers: what the slave wrote, or the end once it is closed. */
		while (p->rq && (used(p) > 0 || at_end(p))) {
			struct waiting *w = p->rq;
			size_t n = used(p) < w->len ? used(p) : w->len;
			for (size_t i = 0; i < n; i++)
				buf[i] = p->out[(p->tail + i) % OUT_SIZE];
			if (server_reply(w->token, n, buf, n) == 0) {
				p->tail += n;
				moved |= n > 0;
			}
			p->rq = w->next;
			free(w);
		}
		/* Slave writers: whole writes, as room is made. */
		while (p->wq && OUT_SIZE - used(p) >= out_len(p, p->wq->data, p->wq->len)) {
			struct waiting *w = p->wq;
			if (server_waiting(w->token)) {
				put(p, w->data, w->len);
				server_reply(w->token, w->len, NULL, 0);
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
	if (sys_ipc_cred(req->token, &cr) < 0)
		return -ESRCH;
	int held = 0;
	for (int i = 0; i < MAX_PTYS; i++)
		held += objs_used(&objs, i) && ptys[i].charged == cr.charged;
	if (held >= SHARE(MAX_PTYS) && !cred_is_root(&cr))
		return -ENFILE;
	int i = objs_alloc(&objs);
	if (i < 0)
		return i;
	struct pty *p = &ptys[i];
	int h = (p->out = malloc(OUT_SIZE)) ? objs_handle(&objs, i, MASTER) : -ENOMEM;
	if (h < 0) {
		free(p->out);
		p->out = NULL;
		objs_free(&objs, i);
		return h;
	}
	p->charged = cr.charged;
	ldisc_init(&p->ld, echo, p, i, 80, 24);
	m->tag = IPC_TAG_HANDLE;
	m->w[1] = i;
	m->w[3] = h;
	return 0;
}

/* An end nobody holds a handle to any more: the master hangs up. */
static void released(int slot, unsigned end)
{
	struct pty *p = &ptys[slot];
	if (end == MASTER) {
		hang_up(p);
		return;
	}
	p->slave = false;
	progress(p);
}

static long master_request(struct pty *p, int id, struct ipc_msg *req, const char *data,
			   struct ipc_msg *m)
{
	static struct io_stat st = { .mode = S_IFCHR | 0600, .blksize = IPC_MAX_BULK };
	struct waiting *w;
	int h;

	switch (IPC_LABEL(req->tag)) {
	case FILE_READ:
		if ((req->w[2] & IO_NOWAIT) &&
		    (p->rq || (used(p) == 0 && !at_end(p))))
			return -EAGAIN;
		if (!(w = malloc(sizeof(*w))))
			return -ENOMEM;
		w->token = req->token;
		w->len = req->w[1] < IPC_MAX_BULK ? req->w[1] : IPC_MAX_BULK;
		SERVER_ENQUEUE(&p->rq, w);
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
		if ((h = objs_handle(&objs, id, SLAVE)) < 0)
			return h;
		p->slave = p->slave_made = true;
		m->tag = IPC_TAG_HANDLE;
		m->w[3] = h;
		return 0;
	case FILE_CLOSE:                /* (an end is closed when its last handle is) */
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
	size_t room = OUT_SIZE - used(p), n;

	switch (IPC_LABEL(req->tag)) {
	case FILE_WRITE:
		if (room >= out_len(p, data, req->rlen) && !p->wq) {
			put(p, data, req->rlen);
			return req->rlen;
		}
		if (req->w[2] & IO_NOWAIT) {
			if (p->wq || (n = put(p, data, req->rlen)) == 0)   /* what fits */
				return -EAGAIN;
			return n;
		}
		if (!(w = malloc(sizeof(*w) + req->rlen)))
			return -ENOMEM;
		w->token = req->token;
		w->len = req->rlen;
		memcpy(w->data, data, req->rlen);
		SERVER_ENQUEUE(&p->wq, w);
		return SERVER_DEFER;    /* (as the master reads) */
	case FILE_CLOSE:
	case FILE_SYNC:
		return 0;
	default:
		return ldisc_request(&p->ld, req, m);
	}
}

/* Badges: BADGE_SERVICE, or an end of a pty (struct objs). */
static long request(struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	if (IPC_LABEL(req->tag) == IPC_LABEL_NOTIFY) {
		if (req->w[0] & IPC_NOTIFY_RELEASED)
			objs_released(&objs, released);
		return 0;
	}
	if (req->badge == BADGE_SERVICE)
		return IPC_LABEL(req->tag) == PTY_OPEN ? open_pty(req, reply) : -ENOSYS;
	unsigned end;
	int id = objs_find(&objs, req->badge, &end);
	if (id < 0)
		return -EBADF;
	struct pty *p = &ptys[id];
	long r = end == SLAVE ? slave_request(p, req, buf, reply)
			      : master_request(p, id, req, buf, reply);
	progress(p);
	return r;
}

int main(void)
{
	static char buf[IPC_MAX_BULK];

	int endpoint = sys_endpoint_create();
	if (endpoint < 0 || objs_init(&objs, endpoint, MAX_PTYS, 2) < 0 ||
	    server_announce(endpoint) < 0)
		return 1;
	server_run(endpoint, buf, sizeof(buf), request);
}
