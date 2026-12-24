/*
 * pipe: the pipe server.
 *
 * PIPE_CREATE makes a pipe and returns a handle to its read end; the
 * write end is fetched with PIPE_WRITER, sent on the read end (a message
 * carries only one handle, and only who holds the pipe may have it).
 * The ends are badged handles: 2n + 2 reads pipe n, 2n + 3 writes it,
 * and the upper half of the badge is the generation of slot n, so that
 * an end of a pipe that is gone never reaches the next one there.
 * (Clients say when they close; one that says so too early would
 * otherwise read what the next pipe carries.)
 *
 * An end is open while its references are: one for each FILE_DUP, less
 * one for each FILE_CLOSE.  A process that is killed says nothing, so
 * the ends' badges are watched too: once no handle to an end is left
 * anywhere, it is closed, whatever was said.  (Otherwise a reader would
 * wait forever for the writer killed with the last write end.)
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

struct pipe {
	bool used;
	uint32_t gen;                   /* of the slot: one more for each pipe */
	uint32_t charged;               /* its maker's (<inix/server.h>, shares) */
	int readers, writers;           /* open references to each end */
	char *buf;                      /* ring buffer */
	size_t head, tail;              /* write at head, read at tail */
	struct waiting *rq, *wq;        /* waiting readers and writers, FIFO */
	struct watchers rwatch, wwatch; /* pollers of each end */
};

static struct pipe pipes[MAX_PIPES];
static int endpoint;

static size_t used(struct pipe *p) { return p->head - p->tail; }

static uint64_t end_badge(int id, bool write_end)
{
	return 2 + 2 * id + write_end + ((uint64_t)pipes[id].gen << 32);
}

/* What poll sees at each end. */
static unsigned read_ready(struct pipe *p)
{
	return (used(p) && !p->rq ? EPOLLIN : 0) | (p->writers ? 0 : EPOLLHUP);
}

static unsigned write_ready(struct pipe *p)
{
	if (!p->readers)
		return EPOLLERR;
	return !p->wq && PIPE_SIZE - used(p) >= PIPE_BUF ? EPOLLOUT : 0;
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

/* Answer whatever waiting requests can be answered now. */
static void progress(struct pipe *p)
{
	static char out[PIPE_SIZE];
	bool moved;

	do {
		moved = false;
		/* Readers: take data, or end of file once the writers are gone. */
		while (p->rq && (used(p) > 0 || p->writers == 0)) {
			struct waiting *w = p->rq;
			size_t n = used(p) < w->len ? used(p) : w->len;
			for (size_t i = 0; i < n; i++)
				out[i] = p->buf[(p->tail + i) % PIPE_SIZE];
			if (reply(w->token, n, out, n) == 0) {
				p->tail += n;
				moved |= n > 0;
			}
			p->rq = w->next;
			free(w);
		}
		/* Writers: whole messages, or EPIPE once the readers are gone. */
		while (p->wq && (p->readers == 0 || PIPE_SIZE - used(p) >= p->wq->len)) {
			struct waiting *w = p->wq;
			if (p->readers == 0) {
				reply(w->token, -EPIPE, NULL, 0);
			} else if (!alive(w->token)) {
				/* gone: the data goes nowhere */
			} else {
				for (size_t i = 0; i < w->len; i++)
					p->buf[p->head++ % PIPE_SIZE] = w->data[i];
				reply(w->token, w->len, NULL, 0);
				moved = true;
			}
			p->wq = w->next;
			free(w);
		}
	} while (moved);

	server_wake(&p->rwatch, read_ready(p));
	server_wake(&p->wwatch, write_ready(p));
	if (p->readers == 0 && p->writers == 0) {
		server_unwatch(&p->rwatch);
		server_unwatch(&p->wwatch);
		free(p->buf);
		*p = (struct pipe){ .gen = p->gen };
	}
}

static long create(uint64_t token, struct ipc_msg *m)
{
	struct cred cr;
	int held = 0;
	if (sys_ipc_cred(token, &cr) < 0)
		return -ESRCH;
	for (int i = 0; i < MAX_PIPES; i++)
		held += pipes[i].used && pipes[i].charged == cr.charged;
	if (held >= SHARE(MAX_PIPES) && !cred_is_root(&cr))
		return -ENFILE;
	for (int i = 0; i < MAX_PIPES; i++) {
		struct pipe *p = &pipes[i];
		if (p->used)
			continue;
		if (!(p->buf = malloc(PIPE_SIZE)))
			return -ENOMEM;
		p->gen++;
		int h = sys_handle_dup_watched(endpoint, end_badge(i, false));
		if (h < 0) {
			free(p->buf);
			return h;
		}
		p->used = true;
		p->charged = cr.charged;
		p->readers = 1;
		m->tag = IPC_TAG_HANDLE;
		m->w[1] = i;
		m->w[3] = h;
		return 0;
	}
	return -ENFILE;
}

/* The write end, for who has the read end. */
static long writer(int id, struct ipc_msg *m)
{
	if (pipes[id].writers)
		return -EINVAL;         /* only once per pipe */
	int h = sys_handle_dup_watched(endpoint, end_badge(id, true));
	if (h < 0)
		return h;
	pipes[id].writers = 1;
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
		if (nowait && (p->rq || (used(p) == 0 && p->writers > 0)))
			return -EAGAIN;
		if (!(w = malloc(sizeof(*w))))
			return -ENOMEM;
		w->token = req->token;
		w->len = req->w[1] < PIPE_SIZE ? req->w[1] : PIPE_SIZE;
		enqueue(&p->rq, w);
		progress(p);
		return SERVER_DEFER;
	case FILE_WRITE:
		if (!write_end)
			return -EBADF;
		if (nowait && p->readers > 0 && (p->wq || room < len)) {
			if (p->wq || room == 0 || len <= PIPE_BUF)
				return -EAGAIN;
			len = room;     /* what fits */
		}
		if (!(w = malloc(sizeof(*w) + len)))
			return -ENOMEM;
		w->token = req->token;
		w->len = len;
		memcpy(w->data, data, len);
		enqueue(&p->wq, w);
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
	case FILE_DUP:
		write_end ? p->writers++ : p->readers++;
		return 0;
	case FILE_CLOSE: {
		int *refs = write_end ? &p->writers : &p->readers;
		if (*refs > 0)
			(*refs)--;
		progress(p);
		return 0;
	}
	case FILE_IOCTL:
		return -ENOTTY;
	default:
		return -ESPIPE;
	}
}

/* The pipe an end's badge is, if it is still there; its end in *write_end. */
static struct pipe *pipe_of(uint64_t badge, bool *write_end)
{
	uint32_t low = badge;
	uint64_t id = (low - 2) / 2;
	*write_end = low & 1;
	if (low < 2 || id >= MAX_PIPES || !pipes[id].used || badge != end_badge(id, *write_end))
		return NULL;
	return &pipes[id];
}

/* Ends nobody holds a handle to any more: closed, by everyone. */
static void released(void)
{
	uint64_t badge;
	bool write_end;
	while (sys_badge_released(endpoint, &badge) == 0) {
		struct pipe *p = pipe_of(badge, &write_end);
		if (!p)
			continue;               /* (a pipe gone already) */
		*(write_end ? &p->writers : &p->readers) = 0;
		progress(p);
	}
}

/* Badges: BADGE_SERVICE, or an end of a pipe (see end_badge). */
static long request(struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	if (IPC_LABEL(req->tag) == IPC_LABEL_NOTIFY) {
		if (req->w[0] & IPC_NOTIFY_RELEASED)
			released();
		return 0;
	}
	if (req->badge == BADGE_SERVICE)
		return IPC_LABEL(req->tag) == PIPE_CREATE ? create(req->token, reply) : -ENOSYS;
	bool write_end;
	struct pipe *p = pipe_of(req->badge, &write_end);
	if (!p)
		return -EBADF;
	if (IPC_LABEL(req->tag) == PIPE_WRITER)
		return write_end ? -EBADF : writer(p - pipes, reply);
	return end_request(p, write_end, req, buf, reply);
}

int main(void)
{
	static char buf[IPC_MAX_BULK];

	endpoint = sys_endpoint_create();
	if (endpoint < 0 || server_announce(endpoint) < 0)
		return 1;
	server_run(endpoint, buf, sizeof(buf), request);
}
