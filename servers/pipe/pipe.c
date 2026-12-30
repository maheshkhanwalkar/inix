/*
 * pipe: the pipe server.
 *
 * PIPE_CREATE makes a pipe and returns a handle to its read end; the
 * write end is fetched with PIPE_WRITER, sent on the read end (a message
 * carries only one handle, and only who holds the pipe may have it).
 * The ends are handles to a pipe's slot (struct objs, <inix/server.h>):
 * end 0 reads, end 1 writes.  An end is open while anyone holds a handle
 * to it: the kernel tells us when the last goes, closed or with its
 * holder killed.  The pipe goes with both ends.
 *
 * Reads with nothing to read wait, unless no writer is left (end of
 * file).  Writes wait until the whole message fits; with no reader left
 * they fail with EPIPE.  Waiting requests are answered as soon as the
 * other side makes progress or goes away; with IO_NOWAIT they do not
 * wait but fail (EAGAIN), or a write of more than PIPE_BUF bytes puts in
 * what fits.  A waiting caller may have
 * gone (interrupted by a signal, to make the call again, or killed):
 * then its read takes nothing and its write puts nothing in.  For epoll,
 * the read end is ready with data (or no writer), the write end with
 * room for PIPE_BUF bytes (or no reader).
 *
 * It keeps eventfds too (PIPE_EVENTFD), so that they can be shared as
 * Linux's are: passed to other processes, and the same counter in a
 * forked child.  An eventfd is a 64-bit count, with one end: a read
 * takes the count (one, for a semaphore), waiting while it is 0; a
 * write adds to it, waiting while the sum would pass EVENT_MAX.  It is
 * ready to read with a count, and to write below EVENT_MAX.
 */
#include <errno.h>
#include <limits.h>
#include <sys/epoll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>

#define PIPE_SIZE  (64 * 1024)      /* holds at least one message */
#define MAX_PIPES  256
#define MAX_EVENTS 1024
#define EVENT_MAX  0xfffffffffffffffeull        /* an eventfd's largest count */

#define nitems(a) (sizeof(a) / sizeof((a)[0]))

struct waiting {
	struct waiting *next;
	uint64_t token;
	size_t len;                     /* read: wanted; write: bytes in data */
	char data[];                    /* write: the data to go in (an eventfd's: its value) */
};

enum { READ_END, WRITE_END };

struct pipe {
	bool reader, writer;            /* each end open (someone holds a handle) */
	bool writer_made;               /* (the write end is given once) */
	char *buf;                      /* ring buffer */
	size_t head, tail;              /* write at head, read at tail */
	struct waiting *rq, *wq;        /* waiting readers and writers, FIFO */
	struct watchers rwatch, wwatch; /* pollers of each end */
};

struct event {
	uint64_t count;
	bool semaphore;
	struct waiting *rq, *wq;        /* waiting readers and writers, FIFO */
	struct watchers watch;
};

/* What is in a slot (struct objs): a pipe, an eventfd (its one end READ_END), or nothing. */
enum kind { FREE, PIPE, EVENT };
static struct thing {
	enum kind kind;
	uint32_t charged;               /* its maker's (<inix/server.h>, shares) */
	union {
		struct pipe pipe;
		struct event event;
	};
} things[MAX_PIPES + MAX_EVENTS];
static struct objs objs;

static size_t used(struct pipe *p) { return p->head - p->tail; }

/* What poll sees at each end. */
static unsigned read_ready(struct pipe *p)
{
	return (used(p) && !p->rq ? EPOLLIN : 0) | (p->writer ? 0 : EPOLLHUP);
}

static unsigned write_ready(struct pipe *p)
{
	if (!p->reader)
		return EPOLLERR;
	return !p->wq && PIPE_SIZE - used(p) >= PIPE_BUF ? EPOLLOUT : 0;
}

/* Answer whatever waiting requests can be answered now. */
static void progress(struct thing *t)
{
	struct pipe *p = &t->pipe;
	static char out[PIPE_SIZE];
	bool moved;

	do {
		moved = false;
		/* Readers: take data, or end of file once the writers are gone. */
		while (p->rq && (used(p) > 0 || !p->writer)) {
			struct waiting *w = p->rq;
			size_t n = used(p) < w->len ? used(p) : w->len;
			for (size_t i = 0; i < n; i++)
				out[i] = p->buf[(p->tail + i) % PIPE_SIZE];
			if (server_reply(w->token, n, out, n) == 0) {
				p->tail += n;
				moved |= n > 0;
			}
			p->rq = w->next;
			free(w);
		}
		/* Writers: whole messages, or EPIPE once the readers are gone. */
		while (p->wq && (!p->reader || PIPE_SIZE - used(p) >= p->wq->len)) {
			struct waiting *w = p->wq;
			if (!p->reader) {
				server_reply(w->token, -EPIPE, NULL, 0);
			} else if (!server_waiting(w->token)) {
				/* gone: the data goes nowhere */
			} else {
				for (size_t i = 0; i < w->len; i++)
					p->buf[p->head++ % PIPE_SIZE] = w->data[i];
				server_reply(w->token, w->len, NULL, 0);
				moved = true;
			}
			p->wq = w->next;
			free(w);
		}
	} while (moved);

	server_wake(&p->rwatch, read_ready(p));
	server_wake(&p->wwatch, write_ready(p));
	if (!p->reader && !p->writer) {
		server_unwatch(&p->rwatch);
		server_unwatch(&p->wwatch);
		free(p->buf);
		*t = (struct thing){ 0 };
		objs_free(&objs, t - things);
	}
}

/*
 * A slot for a new thing of the caller's, of which there may be max in
 * all, each user having SHARE(max) at most: its number, or -errno.
 */
static int new_thing(uint64_t token, enum kind kind, unsigned max)
{
	struct cred cr;
	unsigned all = 0, held = 0;
	if (sys_ipc_cred(token, &cr) < 0)
		return -ESRCH;
	for (size_t i = 0; i < nitems(things); i++) {
		if (things[i].kind == kind) {
			all++;
			held += things[i].charged == cr.charged;
		}
	}
	if (all >= max || (held >= SHARE(max) && !cred_is_root(&cr)))
		return -ENFILE;
	int i = objs_alloc(&objs);
	if (i < 0)
		return i;
	things[i] = (struct thing){ .kind = kind, .charged = cr.charged };
	return i;
}

static void free_thing(int i)
{
	things[i] = (struct thing){ 0 };
	objs_free(&objs, i);
}

static long create(uint64_t token, struct ipc_msg *m)
{
	int i = new_thing(token, PIPE, MAX_PIPES);
	if (i < 0)
		return i;
	struct pipe *p = &things[i].pipe;
	int h = (p->buf = malloc(PIPE_SIZE)) ? objs_handle(&objs, i, READ_END) : -ENOMEM;
	if (h < 0) {
		free(p->buf);
		free_thing(i);
		return h;
	}
	p->reader = true;
	m->tag = IPC_TAG_HANDLE;
	m->w[1] = i;
	m->w[3] = h;
	return 0;
}

/* The write end, for who has the read end. */
static long writer(int id, struct ipc_msg *m)
{
	struct pipe *p = &things[id].pipe;
	if (p->writer_made)
		return -EINVAL;         /* only once per pipe */
	int h = objs_handle(&objs, id, WRITE_END);
	if (h < 0)
		return h;
	p->writer = p->writer_made = true;
	m->tag = IPC_TAG_HANDLE;
	m->w[3] = h;
	return 0;
}

/* A request on an end of a pipe. */
static long end_request(struct thing *t, bool write_end, struct ipc_msg *req,
			const char *data, struct ipc_msg *m)
{
	struct pipe *p = &t->pipe;
	static struct io_stat st = { .mode = S_IFIFO | 0600, .blksize = PIPE_SIZE };
	struct waiting *w;

	bool nowait = req->w[2] & IO_NOWAIT;
	size_t len = req->rlen, room = PIPE_SIZE - used(p);

	switch (IPC_LABEL(req->tag)) {
	case FILE_READ:
		if (write_end)
			return -EBADF;
		/* (Not waiting: only if it would be answered now, not behind others.) */
		if (nowait && (p->rq || (used(p) == 0 && p->writer)))
			return -EAGAIN;
		if (!(w = malloc(sizeof(*w))))
			return -ENOMEM;
		w->token = req->token;
		w->len = req->w[1] < PIPE_SIZE ? req->w[1] : PIPE_SIZE;
		SERVER_ENQUEUE(&p->rq, w);
		progress(t);
		return SERVER_DEFER;
	case FILE_WRITE:
		if (!write_end)
			return -EBADF;
		if (nowait && p->reader && (p->wq || room < len)) {
			if (p->wq || room == 0 || len <= PIPE_BUF)
				return -EAGAIN;
			len = room;     /* what fits */
		}
		if (!(w = malloc(sizeof(*w) + len)))
			return -ENOMEM;
		w->token = req->token;
		w->len = len;
		memcpy(w->data, data, len);
		SERVER_ENQUEUE(&p->wq, w);
		progress(t);
		return SERVER_DEFER;
	case FILE_STAT:
		m->sbuf = &st;
		m->slen = sizeof(st);
		return 0;
	case FILE_POLL:
		if (write_end)
			return server_poll(&p->wwatch, req, write_ready(p));
		return server_poll(&p->rwatch, req, read_ready(p));
	case FILE_CLOSE:
		return 0;               /* (an end is closed when its last handle is) */
	case FILE_IOCTL:
		return -ENOTTY;
	default:
		return -ESPIPE;
	}
}

/* ------------------------------------------------------------ eventfds */

static unsigned event_ready(struct event *e)
{
	return (e->count && !e->rq ? EPOLLIN : 0) | (e->count < EVENT_MAX && !e->wq ? EPOLLOUT : 0);
}

/* Answer the waiting reads and writes that can be answered now. */
static void event_progress(struct event *e)
{
	bool moved;

	do {
		moved = false;
		while (e->rq && e->count) {
			struct waiting *w = e->rq;
			uint64_t v = e->semaphore ? 1 : e->count;
			if (server_reply(w->token, sizeof(v), &v, sizeof(v)) == 0) {
				e->count -= v;
				moved = true;
			}
			e->rq = w->next;
			free(w);
		}
		while (e->wq) {
			struct waiting *w = e->wq;
			uint64_t v;
			memcpy(&v, w->data, sizeof(v));
			if (v > EVENT_MAX - e->count)
				break;
			if (server_waiting(w->token)) {
				e->count += v;
				server_reply(w->token, sizeof(v), NULL, 0);
				moved |= v > 0;
			}
			e->wq = w->next;
			free(w);
		}
	} while (moved);
	server_wake(&e->watch, event_ready(e));
}

/* PIPE_EVENTFD: w0 the count, w1 PIPE_EVENT_* -> w3 its handle. */
static long event_create(uint64_t token, struct ipc_msg *req, struct ipc_msg *m)
{
	if (req->w[1] & ~PIPE_EVENT_SEMAPHORE)
		return -EINVAL;
	int i = new_thing(token, EVENT, MAX_EVENTS);
	if (i < 0)
		return i;
	int h = objs_handle(&objs, i, READ_END);
	if (h < 0) {
		free_thing(i);
		return h;
	}
	things[i].event.count = req->w[0];
	things[i].event.semaphore = req->w[1] & PIPE_EVENT_SEMAPHORE;
	m->tag = IPC_TAG_HANDLE;
	m->w[3] = h;
	return 0;
}

static long event_request(struct event *e, struct ipc_msg *req, const char *data, struct ipc_msg *m)
{
	static struct io_stat st = { .mode = 0600 };    /* (an "anonymous inode", as Linux's) */
	struct waiting *w;
	bool nowait = req->w[2] & IO_NOWAIT;
	uint64_t v;

	switch (IPC_LABEL(req->tag)) {
	case FILE_READ:
		if (req->w[1] < sizeof(v))
			return -EINVAL;
		if (nowait && (e->rq || !e->count))
			return -EAGAIN;
		if (!(w = malloc(sizeof(*w))))
			return -ENOMEM;
		w->token = req->token;
		w->len = sizeof(v);
		SERVER_ENQUEUE(&e->rq, w);
		event_progress(e);
		return SERVER_DEFER;
	case FILE_WRITE:
		if (req->rlen < sizeof(v))
			return -EINVAL;
		memcpy(&v, data, sizeof(v));
		if (v == ~0ull)
			return -EINVAL;
		if (nowait && (e->wq || v > EVENT_MAX - e->count))
			return -EAGAIN;
		if (!(w = malloc(sizeof(*w) + sizeof(v))))
			return -ENOMEM;
		w->token = req->token;
		w->len = sizeof(v);
		memcpy(w->data, &v, sizeof(v));
		SERVER_ENQUEUE(&e->wq, w);
		event_progress(e);
		return SERVER_DEFER;
	case FILE_STAT:
		m->sbuf = &st;
		m->slen = sizeof(st);
		return 0;
	case FILE_POLL:
		return server_poll(&e->watch, req, event_ready(e));
	case FILE_CLOSE:
		return 0;
	case FILE_IOCTL:
		return -ENOTTY;
	default:
		return -ESPIPE;
	}
}

/* An eventfd nobody holds: those still waiting on it were killed. */
static void event_free(int slot)
{
	struct event *e = &things[slot].event;
	for (struct waiting *w; (w = e->rq) || (w = e->wq); ) {
		*(w == e->rq ? &e->rq : &e->wq) = w->next;
		free(w);
	}
	server_unwatch(&e->watch);
	free_thing(slot);
}

/* ------------------------------------------------------------ requests */

/* An end nobody holds a handle to any more: closed, by everyone. */
static void released(int slot, unsigned end)
{
	struct thing *t = &things[slot];
	if (t->kind == EVENT) {
		event_free(slot);
		return;
	}
	*(end == WRITE_END ? &t->pipe.writer : &t->pipe.reader) = false;
	progress(t);
}

/* Badges: BADGE_SERVICE, or an end of a pipe (struct objs). */
static long request(struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	if (IPC_LABEL(req->tag) == IPC_LABEL_NOTIFY) {
		if (req->w[0] & IPC_NOTIFY_RELEASED)
			objs_released(&objs, released);
		return 0;
	}
	if (req->badge == BADGE_SERVICE) {
		switch (IPC_LABEL(req->tag)) {
		case PIPE_CREATE:
			return create(req->token, reply);
		case PIPE_EVENTFD:
			return event_create(req->token, req, reply);
		default:
			return -ENOSYS;
		}
	}
	unsigned end;
	int id = objs_find(&objs, req->badge, &end);
	if (id < 0)
		return -EBADF;
	if (things[id].kind == EVENT)
		return event_request(&things[id].event, req, buf, reply);
	if (IPC_LABEL(req->tag) == PIPE_WRITER)
		return end == WRITE_END ? -EBADF : writer(id, reply);
	return end_request(&things[id], end == WRITE_END, req, buf, reply);
}

int main(void)
{
	static char buf[IPC_MAX_BULK];

	int endpoint = sys_endpoint_create();
	if (endpoint < 0 || objs_init(&objs, endpoint, nitems(things), 2) < 0 ||
	    server_announce(endpoint) < 0)
		return 1;
	server_run(endpoint, buf, sizeof(buf), request);
}
