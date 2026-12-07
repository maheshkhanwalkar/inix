/*
 * pipe: the pipe server.
 *
 * PIPE_CREATE makes a pipe and returns a handle to its read end; the
 * write end is fetched with PIPE_WRITER (a message carries only one
 * handle).  The ends are badged handles: badge 2n + 2 reads pipe n,
 * 2n + 3 writes it.
 *
 * Reads with nothing to read wait, unless no writer is left (end of
 * file).  Writes wait until the whole message fits; with no reader left
 * they fail with EPIPE.  Waiting requests are answered as soon as the
 * other side makes progress or goes away.
 */
#include <errno.h>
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
	int readers, writers;           /* open references to each end */
	char *buf;                      /* ring buffer */
	size_t head, tail;              /* write at head, read at tail */
	struct waiting *rq, *wq;        /* waiting readers and writers, FIFO */
};

static struct pipe pipes[MAX_PIPES];
static int endpoint;

static size_t used(struct pipe *p) { return p->head - p->tail; }

static void enqueue(struct waiting **q, struct waiting *w)
{
	w->next = NULL;
	while (*q)
		q = &(*q)->next;
	*q = w;
}

static void reply(uint64_t token, long result, const void *data, size_t len)
{
	struct ipc_msg m = { .w = { result }, .sbuf = data, .slen = len };
	ipc_reply(token, &m);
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
				out[i] = p->buf[p->tail++ % PIPE_SIZE];
			reply(w->token, n, out, n);
			p->rq = w->next;
			free(w);
			moved |= n > 0;
		}
		/* Writers: whole messages, or EPIPE once the readers are gone. */
		while (p->wq && (p->readers == 0 || PIPE_SIZE - used(p) >= p->wq->len)) {
			struct waiting *w = p->wq;
			if (p->readers == 0) {
				reply(w->token, -EPIPE, NULL, 0);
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

	if (p->readers == 0 && p->writers == 0) {
		free(p->buf);
		*p = (struct pipe){ 0 };
	}
}

static long create(struct ipc_msg *m)
{
	for (int i = 0; i < MAX_PIPES; i++) {
		struct pipe *p = &pipes[i];
		if (p->used)
			continue;
		if (!(p->buf = malloc(PIPE_SIZE)))
			return -ENOMEM;
		int h = sys_handle_dup(endpoint, 2 * i + 2);
		if (h < 0) {
			free(p->buf);
			return h;
		}
		p->used = true;
		p->readers = 1;
		m->tag = IPC_TAG_HANDLE;
		m->w[1] = i;
		m->w[3] = h;
		return 0;
	}
	return -ENFILE;
}

static long writer(uint64_t id, struct ipc_msg *m)
{
	if (id >= MAX_PIPES || !pipes[id].used || pipes[id].writers)
		return -EINVAL;         /* only once per pipe */
	int h = sys_handle_dup(endpoint, 2 * id + 3);
	if (h < 0)
		return h;
	pipes[id].writers = 1;
	m->tag = IPC_TAG_HANDLE;
	m->w[3] = h;
	return 0;
}

/* A request on an end of a pipe.  Returns false if the reply waits. */
static bool end_request(struct pipe *p, bool write_end, const struct ipc_msg *req,
			const char *data, struct ipc_msg *m, uint64_t token)
{
	static struct stat st = { .st_mode = S_IFIFO | 0600, .st_blksize = PIPE_SIZE };
	struct waiting *w;

	switch (IPC_LABEL(req->tag)) {
	case FILE_READ:
		if (write_end) {
			m->w[0] = -EBADF;
			return true;
		}
		if (!(w = malloc(sizeof(*w)))) {
			m->w[0] = -ENOMEM;
			return true;
		}
		w->token = token;
		w->len = req->w[1] < PIPE_SIZE ? req->w[1] : PIPE_SIZE;
		enqueue(&p->rq, w);
		progress(p);
		return false;
	case FILE_WRITE:
		if (!write_end) {
			m->w[0] = -EBADF;
			return true;
		}
		if (!(w = malloc(sizeof(*w) + req->rlen))) {
			m->w[0] = -ENOMEM;
			return true;
		}
		w->token = token;
		w->len = req->rlen;
		memcpy(w->data, data, req->rlen);
		enqueue(&p->wq, w);
		progress(p);
		return false;
	case FILE_STAT:
		m->sbuf = &st;
		m->slen = sizeof(st);
		return true;
	case FILE_DUP:
		write_end ? p->writers++ : p->readers++;
		return true;
	case FILE_CLOSE:
		write_end ? p->writers-- : p->readers--;
		progress(p);
		return true;
	case FILE_IOCTL:
		m->w[0] = -ENOTTY;
		return true;
	default:
		m->w[0] = -ESPIPE;
		return true;
	}
}

int main(void)
{
	static char buf[IPC_MAX_BULK];
	struct ipc_msg m = { 0 };
	uint64_t token = 0;

	endpoint = sys_endpoint_create();
	if (endpoint < 0 || server_announce(endpoint) < 0)
		return 1;
	for (;;) {
		if (server_reply_recv(token, endpoint, &m, buf, sizeof(buf)) < 0) {
			token = 0;
			m = (struct ipc_msg){ 0 };
			continue;
		}
		token = m.token;
		struct ipc_msg req = m;
		m = (struct ipc_msg){ 0 };
		if (req.tag & IPC_TAG_HANDLE) {
			sys_handle_close(req.w[3]);
			m.w[0] = -EINVAL;
			continue;
		}
		if (req.badge == BADGE_SERVICE) {
			switch (IPC_LABEL(req.tag)) {
			case PIPE_CREATE: m.w[0] = create(&m); break;
			case PIPE_WRITER: m.w[0] = writer(req.w[0], &m); break;
			default: m.w[0] = -ENOSYS; break;
			}
			continue;
		}
		uint64_t id = (req.badge - 2) / 2;
		if (req.badge < 2 || id >= MAX_PIPES || !pipes[id].used) {
			m.w[0] = -EBADF;
			continue;
		}
		if (!end_request(&pipes[id], req.badge & 1, &req, buf, &m, token))
			token = 0;      /* answered later */
	}
}
