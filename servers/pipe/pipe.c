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

#define PIPE_SIZE (64 * 1024)       /* holds at least one message */
#define MAX_PIPES 256

struct waiting {
	struct waiting *next;
	uint64_t token;
	size_t len;                     /* read: wanted; write: bytes in data */
	char data[];                    /* write: the data to go in */
};

enum { READ_END, WRITE_END };

struct pipe {
	uint32_t charged;               /* its maker's (<inix/server.h>, shares) */
	bool reader, writer;            /* each end open (someone holds a handle) */
	bool writer_made;               /* (the write end is given once) */
	char *buf;                      /* ring buffer */
	size_t head, tail;              /* write at head, read at tail */
	struct waiting *rq, *wq;        /* waiting readers and writers, FIFO */
	struct watchers rwatch, wwatch; /* pollers of each end */
};

static struct pipe pipes[MAX_PIPES];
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
static void progress(struct pipe *p)
{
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
		*p = (struct pipe){ 0 };
		objs_free(&objs, p - pipes);
	}
}

static long create(uint64_t token, struct ipc_msg *m)
{
	struct cred cr;
	int held = 0;
	if (sys_ipc_cred(token, &cr) < 0)
		return -ESRCH;
	for (int i = 0; i < MAX_PIPES; i++)
		held += objs_used(&objs, i) && pipes[i].charged == cr.charged;
	if (held >= SHARE(MAX_PIPES) && !cred_is_root(&cr))
		return -ENFILE;
	int i = objs_alloc(&objs);
	if (i < 0)
		return i;
	struct pipe *p = &pipes[i];
	int h = (p->buf = malloc(PIPE_SIZE)) ? objs_handle(&objs, i, READ_END) : -ENOMEM;
	if (h < 0) {
		free(p->buf);
		p->buf = NULL;
		objs_free(&objs, i);
		return h;
	}
	p->charged = cr.charged;
	p->reader = true;
	m->tag = IPC_TAG_HANDLE;
	m->w[1] = i;
	m->w[3] = h;
	return 0;
}

/* The write end, for who has the read end. */
static long writer(int id, struct ipc_msg *m)
{
	if (pipes[id].writer_made)
		return -EINVAL;         /* only once per pipe */
	int h = objs_handle(&objs, id, WRITE_END);
	if (h < 0)
		return h;
	pipes[id].writer = pipes[id].writer_made = true;
	m->tag = IPC_TAG_HANDLE;
	m->w[3] = h;
	return 0;
}

/* A request on an end of a pipe. */
static long end_request(struct pipe *p, bool write_end, struct ipc_msg *req,
			const char *data, struct ipc_msg *m)
{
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
		progress(p);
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
		progress(p);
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

/* An end nobody holds a handle to any more: closed, by everyone. */
static void released(int slot, unsigned end)
{
	struct pipe *p = &pipes[slot];
	*(end == WRITE_END ? &p->writer : &p->reader) = false;
	progress(p);
}

/* Badges: BADGE_SERVICE, or an end of a pipe (struct objs). */
static long request(struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	if (IPC_LABEL(req->tag) == IPC_LABEL_NOTIFY) {
		if (req->w[0] & IPC_NOTIFY_RELEASED)
			objs_released(&objs, released);
		return 0;
	}
	if (req->badge == BADGE_SERVICE)
		return IPC_LABEL(req->tag) == PIPE_CREATE ? create(req->token, reply) : -ENOSYS;
	unsigned end;
	int id = objs_find(&objs, req->badge, &end);
	if (id < 0)
		return -EBADF;
	if (IPC_LABEL(req->tag) == PIPE_WRITER)
		return end == WRITE_END ? -EBADF : writer(id, reply);
	return end_request(&pipes[id], end == WRITE_END, req, buf, reply);
}

int main(void)
{
	static char buf[IPC_MAX_BULK];

	int endpoint = sys_endpoint_create();
	if (endpoint < 0 || objs_init(&objs, endpoint, MAX_PIPES, 2) < 0 ||
	    server_announce(endpoint) < 0)
		return 1;
	server_run(endpoint, buf, sizeof(buf), request);
}
