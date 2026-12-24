/*
 * local: local sockets (AF_UNIX), between processes of this machine.
 *
 * LOCAL_SOCKET makes a socket and LOCAL_PAIR a second one connected to
 * it (socketpair); the SOCK_* requests bind, listen, accept, connect,
 * send and receive (see <inix/proto.h>).  A socket is an open file: its
 * handle is badged 2 + its slot, with the slot's generation in the
 * upper half (as the pipe server's ends), and FILE_READ, FILE_WRITE,
 * FILE_POLL, FILE_DUP and FILE_CLOSE work on it.
 *
 * Three kinds: streams (bytes), datagrams (messages, each to a name or
 * to the connected one), and sequenced packets (messages on a
 * connection).  What is sent waits in the receiving socket, up to
 * BUF_SIZE bytes: a send waits until all of it fits (a stream's whole
 * write, or one message), or with MSG_DONTWAIT puts in what fits (a
 * stream) or fails (EAGAIN).  A connection is made at once, as Linux
 * makes one: the listener's queue gets the new socket of its side, for
 * accept, unless the queue is full (backlog), when connect waits.
 *
 * Every request that may wait -- receive, send, accept, a connect to a
 * full queue -- is queued and answered by progress(), once its caller
 * is known to be still waiting: a caller gone (a signal interrupted it,
 * or it was killed) takes no data and puts none in.
 *
 * Names are kept here, by the bytes the client sends (libc makes paths
 * absolute), so an abstract name, a NUL byte first, is a name like any;
 * one goes when its socket does.
 */
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include <inix/sys/ucred.h>

#define MAX_SOCKS       1024
#define BUF_SIZE        (2 * IPC_MAX_BULK)      /* what may wait to be read in a socket */
#define MAX_BACKLOG     128
#define NONE            (-1)

/* What waits to be read: one message, or bytes written to a stream. */
struct chunk {
	struct chunk *next;
	size_t len, off;                /* bytes of data, and how many were read (streams) */
	size_t namelen;                 /* the sender's name, before the data (datagrams) */
	char bytes[];                   /* the name, then the data */
};

/* A request that waits (see progress()). */
struct waiting {
	struct waiting *next;
	uint64_t token;
	uint64_t flags;                 /* MSG_*, SOCK_RECV_NAME */
	size_t len;                     /* receive: most bytes; send: bytes of data */
	int client;                     /* connect: the connecting socket */
	uint32_t client_gen;
	size_t namelen;                 /* send: the destination's name, before the data */
	char bytes[];
};

struct sock {
	bool used;
	uint32_t gen;                   /* of the slot: one more for each socket */
	int type;                       /* SOCK_STREAM, SOCK_DGRAM, SOCK_SEQPACKET */
	int refs;                       /* open references; 0: in a listener's queue */
	bool bound;                     /* the name is its own (an accepted one has its listener's) */
	bool listening;
	bool hangup;                    /* it was connected, and the peer is gone */
	bool shut_rd, shut_wr;
	int peer;                       /* the connected socket, or NONE */
	size_t namelen, dstlen;
	char name[LOCAL_NAME_MAX];      /* its address (namelen 0: none) */
	char dst[LOCAL_NAME_MAX];       /* a datagram socket's connected name */
	struct chunk *q, **qtail;       /* what waits to be read */
	size_t queued;                  /* bytes in q */
	struct waiting *readers, *senders, *acceptors, *connectors;
	int backlog, npending;          /* listening: the queue of connections */
	int pending, next_pending;      /* its first; and the next after this one */
	int32_t pid;                    /* who made it, or connected it */
	uint32_t uid, gid;
	uint32_t charged;               /* for it (<inix/server.h>, shares) */
	bool exempt;                    /* ... the machine's root, held to none */
	struct watchers watch;
};

static struct sock socks[MAX_SOCKS];
static int endpoint;

static uint64_t badge(int id)
{
	return 2 + (uint64_t)id + ((uint64_t)socks[id].gen << 32);
}

static bool message_kind(const struct sock *s)
{
	return s->type != SOCK_STREAM;
}

static void enqueue(struct waiting **q, struct waiting *w)
{
	w->next = NULL;
	while (*q)
		q = &(*q)->next;
	*q = w;
}

/* Is the caller still waiting for this answer? */
static bool alive(uint64_t token)
{
	struct cred cr;
	return sys_ipc_cred(token, &cr) >= 0;
}

static long answer(uint64_t token, long result, const void *data, size_t len)
{
	struct ipc_msg m = { .w = { result }, .sbuf = data, .slen = len };
	return ipc_reply(token, &m);
}

/* Who is calling: the credentials a socket keeps (SO_PEERCRED). */
static void take_cred(struct sock *s, uint64_t token)
{
	struct cred cr = { 0 };
	long pid = sys_ipc_cred(token, &cr);
	s->pid = pid > 0 ? pid : 0;
	s->uid = cr.uid;
	s->gid = cr.gid;
}

/* A new socket, charged to whom 'charged' says (unless exempt), or -ENFILE. */
static int alloc(int type, uint32_t charged, bool exempt)
{
	int held = 0;
	for (int i = 0; i < MAX_SOCKS; i++)
		held += socks[i].used && socks[i].charged == charged;
	if (held >= SHARE(MAX_SOCKS) && !exempt)
		return -ENFILE;
	for (int i = 0; i < MAX_SOCKS; i++) {
		struct sock *s = &socks[i];
		if (s->used)
			continue;
		*s = (struct sock){ .used = true, .gen = s->gen + 1, .type = type, .refs = 1,
				    .peer = NONE, .pending = NONE, .next_pending = NONE,
				    .charged = charged, .exempt = exempt };
		s->qtail = &s->q;
		return i;
	}
	return -ENFILE;
}

/* The same, for the caller. */
static int alloc_for(int type, uint64_t token)
{
	struct cred cr;
	if (sys_ipc_cred(token, &cr) < 0)
		return -ESRCH;
	return alloc(type, cr.charged, cred_is_root(&cr));
}

/* The bound socket of that name, or NONE. */
static int named(const char *name, size_t len)
{
	for (int i = 0; i < MAX_SOCKS; i++)
		if (socks[i].bound && socks[i].namelen == len && memcmp(socks[i].name, name, len) == 0)
			return i;
	return NONE;
}

static void fail_all(struct waiting **q, long err)
{
	while (*q) {
		struct waiting *w = *q;
		*q = w->next;
		answer(w->token, err, NULL, 0);
		free(w);
	}
}

/* A socket goes: its peer is hung up on, and its queue of connections goes too. */
static void destroy(int id)
{
	struct sock *s = &socks[id];

	while (s->q) {
		struct chunk *c = s->q;
		s->q = c->next;
		free(c);
	}
	if (s->peer != NONE) {
		socks[s->peer].peer = NONE;
		socks[s->peer].hangup = true;
	}
	while (s->pending != NONE) {
		int p = s->pending;
		s->pending = socks[p].next_pending;
		destroy(p);
	}
	fail_all(&s->readers, -EBADF);
	fail_all(&s->senders, -EBADF);
	fail_all(&s->acceptors, -EBADF);
	fail_all(&s->connectors, -ECONNREFUSED);
	server_unwatch(&s->watch);
	*s = (struct sock){ .gen = s->gen };
}

/* ------------------------------------------------------------ data */

/*
 * Where a send from s goes, or -errno: a connection's peer; for
 * datagrams the socket named, or else the peer (socketpair) or the
 * connected name.
 */
static int target(struct sock *s, const char *name, size_t namelen)
{
	if (!message_kind(s) || s->type == SOCK_SEQPACKET) {
		if (s->peer == NONE)
			return s->hangup ? -EPIPE : -ENOTCONN;
		if (namelen)
			return -EISCONN;
		return s->shut_wr ? -EPIPE : s->peer;
	}
	if (s->shut_wr)
		return -EPIPE;
	if (!namelen && (s->peer != NONE || s->hangup))
		return s->peer != NONE ? s->peer : -ECONNREFUSED;
	if (!namelen) {
		name = s->dst;
		namelen = s->dstlen;
	}
	if (!namelen)
		return -ENOTCONN;
	int t = named(name, namelen);
	if (t == NONE)
		return -ENOENT;
	if (socks[t].type != SOCK_DGRAM)
		return -EPROTOTYPE;
	return socks[t].shut_rd ? -ECONNREFUSED : t;
}

/* Put len bytes of data, from socket 'from', in t's queue. */
static bool deliver(int from, int t, const char *data, size_t len)
{
	struct sock *s = &socks[from], *d = &socks[t];
	size_t namelen = d->type == SOCK_DGRAM ? s->namelen : 0;
	struct chunk *c = malloc(sizeof(*c) + namelen + len);

	if (!c)
		return false;
	*c = (struct chunk){ .len = len, .namelen = namelen };
	memcpy(c->bytes, s->name, namelen);
	memcpy(c->bytes + namelen, data, len);
	*d->qtail = c;
	d->qtail = &c->next;
	d->queued += len;
	return true;
}

/* Has the stream or connection reached its end (for reading)? */
static bool at_end(const struct sock *s)
{
	return s->shut_rd || s->hangup || (s->peer != NONE && socks[s->peer].shut_wr);
}

/*
 * What a receive would take now, into out (the sender's name first if
 * asked, *namelen bytes): its result, with *n the bytes to send back and
 * *took the bytes it takes from the queue; -EAGAIN if it has to wait.
 */
static long peek(struct sock *s, const struct waiting *w, char *out, size_t *n, size_t *took,
		 size_t *namelen)
{
	bool want_name = w->flags & SOCK_RECV_NAME;
	*n = *took = *namelen = 0;
	if (s->listening)
		return -ENOTCONN;
	if (!s->q) {
		if (at_end(s))
			return 0;
		if (s->type != SOCK_DGRAM && s->peer == NONE)
			return -ENOTCONN;
		return -EAGAIN;
	}
	if (!message_kind(s)) {
		if ((w->flags & MSG_WAITALL) && s->queued < w->len && !at_end(s))
			return -EAGAIN;
		for (struct chunk *c = s->q; c && *n < w->len; c = c->next) {
			size_t k = c->len - c->off;
			if (k > w->len - *n)
				k = w->len - *n;
			memcpy(out + *n, c->bytes + c->off, k);
			*n += k;
		}
		*took = *n;
		return *n;
	}
	struct chunk *c = s->q;
	size_t k = c->len < w->len ? c->len : w->len, name = want_name ? c->namelen : 0;
	memcpy(out, c->bytes, name);
	memcpy(out + name, c->bytes + c->namelen, k);
	*n = name + k;
	*namelen = name;
	*took = c->len;                 /* (what does not fit is lost) */
	return w->flags & MSG_TRUNC ? (long)c->len : (long)k;
}

/* Take what a receive took from the queue. */
static void consume(struct sock *s, size_t took)
{
	if (message_kind(s)) {
		struct chunk *c = s->q;
		s->q = c->next;
		s->queued -= c->len;
		free(c);
	} else {
		s->queued -= took;
		while (took) {
			struct chunk *c = s->q;
			size_t k = c->len - c->off < took ? c->len - c->off : took;
			c->off += k;
			took -= k;
			if (c->off == c->len) {
				s->q = c->next;
				free(c);
			}
		}
	}
	if (!s->q)
		s->qtail = &s->q;
}

/* ------------------------------------------------------- connections */

/*
 * Connect socket c to listener l: the new socket of l's side goes in its
 * queue, charged to c's maker, who asked for it.
 */
static long connect_now(int c, int l)
{
	int a = alloc(socks[c].type, socks[c].charged, socks[c].exempt);
	if (a < 0)
		return a;
	struct sock *ls = &socks[l], *as = &socks[a];
	as->refs = 0;
	memcpy(as->name, ls->name, ls->namelen);
	as->namelen = ls->namelen;
	as->pid = ls->pid;
	as->uid = ls->uid;
	as->gid = ls->gid;
	as->peer = c;
	socks[c].peer = a;
	/* At the end of the queue. */
	int *p = &ls->pending;
	while (*p != NONE)
		p = &socks[*p].next_pending;
	*p = a;
	ls->npending++;
	return 0;
}

static bool queue_full(const struct sock *l)
{
	return l->npending >= l->backlog;
}

/* ---------------------------------------------------------- progress */

/* What poll sees. */
static unsigned ready(int id)
{
	struct sock *s = &socks[id];
	unsigned r = 0;

	if (s->listening)
		return s->pending != NONE && !s->acceptors ? EPOLLIN : 0;
	if ((s->q && !s->readers) || at_end(s))
		r |= EPOLLIN;
	if (s->hangup || (s->peer != NONE && socks[s->peer].shut_wr))
		r |= EPOLLRDHUP;
	if (s->hangup)
		r |= EPOLLHUP;
	if (s->type == SOCK_DGRAM) {
		int t = s->peer != NONE ? s->peer : s->dstlen ? named(s->dst, s->dstlen) : NONE;
		if (!s->senders && (t == NONE || BUF_SIZE - socks[t].queued >= PIPE_BUF))
			r |= EPOLLOUT;
	} else if (s->peer != NONE && !s->senders && !s->shut_wr &&
		   BUF_SIZE - socks[s->peer].queued >= PIPE_BUF) {
		r |= EPOLLOUT;
	}
	return r;
}

/* Answer the first reader of s, if it can be; true if it was. */
static bool serve_reader(struct sock *s)
{
	static char out[LOCAL_NAME_MAX + IPC_MAX_BULK];
	struct waiting *w = s->readers;
	size_t n, took, namelen;
	long r = peek(s, w, out, &n, &took, &namelen);

	if (r == -EAGAIN && !(w->flags & MSG_DONTWAIT))
		return false;
	struct ipc_msg m = { .w = { r, namelen }, .sbuf = out, .slen = n };
	/* (A message is taken even if empty.) */
	bool takes = r >= 0 && (took || (message_kind(s) && s->q)) && !(w->flags & MSG_PEEK);
	if (ipc_reply(w->token, &m) == 0 && takes)
		consume(s, took);
	s->readers = w->next;
	free(w);
	return true;
}

/* Answer the first sender of s, if it can be; true if it was. */
static bool serve_sender(int id)
{
	struct sock *s = &socks[id];
	struct waiting *w = s->senders;
	const char *data = w->bytes + w->namelen;
	long r = target(s, w->bytes, w->namelen);

	if (r >= 0) {
		struct sock *d = &socks[r];
		size_t room = BUF_SIZE - d->queued, n = w->len;
		if (message_kind(d) && n > BUF_SIZE) {
			r = -EMSGSIZE;
		} else if (n > room) {
			if (!(w->flags & MSG_DONTWAIT))
				return false;
			if (message_kind(d) || room == 0)
				r = -EAGAIN;
			else
				n = room;       /* a stream takes what fits */
		}
		if (r >= 0 && n == 0 && !message_kind(d)) {
			r = 0;                  /* (nothing to put in a stream) */
		} else if (r >= 0) {
			if (alive(w->token) && deliver(id, r, data, n))
				r = n;
			else
				r = -ENOMEM;    /* (or nobody to tell) */
		}
	}
	answer(w->token, r, NULL, 0);
	s->senders = w->next;
	free(w);
	return true;
}

/* Answer the first acceptor of listener s, if it can be; true if it was. */
static bool serve_acceptor(struct sock *s)
{
	struct waiting *w = s->acceptors;

	if (s->pending == NONE) {
		if (!(w->flags & MSG_DONTWAIT))
			return false;
		answer(w->token, -EAGAIN, NULL, 0);
	} else if (alive(w->token)) {
		int a = s->pending;
		int h = sys_handle_dup(endpoint, badge(a));
		struct sock *peer = &socks[socks[a].peer != NONE ? socks[a].peer : a];
		struct ipc_msg m = { .tag = IPC_TAG_HANDLE, .w = { 0, 0, 0, h },
				     .sbuf = peer->name,
				     .slen = socks[a].peer != NONE ? peer->namelen : 0 };
		if (h < 0) {
			answer(w->token, h, NULL, 0);
		} else {
			if (ipc_reply(w->token, &m) == 0) {
				s->pending = socks[a].next_pending;
				socks[a].next_pending = NONE;
				s->npending--;
				socks[a].refs = 1;
			}
			sys_handle_close(h);    /* (the caller has its own) */
		}
	}
	s->acceptors = w->next;
	free(w);
	return true;
}

/* Let the first waiting connect of listener s in, if it can be; true if it was. */
static bool serve_connector(int id)
{
	struct sock *s = &socks[id];
	struct waiting *w = s->connectors;
	struct sock *c = &socks[w->client];

	if (queue_full(s))
		return false;
	long r = 0;
	if (!c->used || c->gen != w->client_gen || c->peer != NONE)
		r = -EBADF;
	else if (alive(w->token))
		r = connect_now(w->client, id);
	answer(w->token, r, NULL, 0);
	s->connectors = w->next;
	free(w);
	return true;
}

/* Answer whatever waiting requests can be answered now, and tell pollers. */
static void progress(void)
{
	bool moved;
	do {
		moved = false;
		for (int i = 0; i < MAX_SOCKS; i++) {
			struct sock *s = &socks[i];
			if (!s->used)
				continue;
			while (s->readers && serve_reader(s))
				moved = true;
			while (s->senders && serve_sender(i))
				moved = true;
			while (s->connectors && serve_connector(i))
				moved = true;
			while (s->acceptors && serve_acceptor(s))
				moved = true;
		}
	} while (moved);
	for (int i = 0; i < MAX_SOCKS; i++)
		if (socks[i].used)
			server_wake(&socks[i].watch, ready(i));
}

/* ---------------------------------------------------------- requests */

static long wait_on(struct waiting **q, const struct ipc_msg *req, uint64_t flags, size_t len,
		    const char *name, size_t namelen, const char *data)
{
	/* Not waiting, and others are: it would have to wait behind them. */
	if ((flags & MSG_DONTWAIT) && *q)
		return -EAGAIN;
	struct waiting *w = malloc(sizeof(*w) + namelen + (data ? len : 0));
	if (!w)
		return -ENOMEM;
	*w = (struct waiting){ .token = req->token, .flags = flags, .len = len,
			       .namelen = namelen };
	memcpy(w->bytes, name, namelen);
	if (data)
		memcpy(w->bytes + namelen, data, len);
	enqueue(q, w);
	progress();
	return SERVER_DEFER;
}

static long new_socket(const struct ipc_msg *req, struct ipc_msg *reply)
{
	int type = req->w[0];
	if (type != SOCK_STREAM && type != SOCK_DGRAM && type != SOCK_SEQPACKET)
		return -EPROTONOSUPPORT;
	int id = alloc_for(type, req->token);
	if (id < 0)
		return id;
	int h = sys_handle_dup(endpoint, badge(id));
	if (h < 0) {
		destroy(id);
		return h;
	}
	take_cred(&socks[id], req->token);
	reply->tag = IPC_TAG_HANDLE;
	reply->w[3] = h;
	return 0;
}

/* socketpair: another socket, connected to the new one s. */
static long pair(int id, const struct ipc_msg *req, struct ipc_msg *reply)
{
	struct sock *s = &socks[id];
	if (s->peer != NONE || s->hangup || s->listening || s->bound)
		return -EINVAL;
	int t = alloc_for(s->type, req->token);
	if (t < 0)
		return t;
	int h = sys_handle_dup(endpoint, badge(t));
	if (h < 0) {
		destroy(t);
		return h;
	}
	take_cred(&socks[t], req->token);
	s = &socks[id];
	s->peer = t;
	socks[t].peer = id;
	reply->tag = IPC_TAG_HANDLE;
	reply->w[3] = h;
	return 0;
}

static long do_bind(struct sock *s, const char *name, size_t len)
{
	if (len == 0 || len > LOCAL_NAME_MAX)
		return -EINVAL;
	if (s->namelen || s->peer != NONE)
		return -EINVAL;
	if (named(name, len) != NONE)
		return -EADDRINUSE;
	memcpy(s->name, name, len);
	s->namelen = len;
	s->bound = true;
	return 0;
}

static long do_connect(int id, const struct ipc_msg *req, const char *name, size_t len)
{
	struct sock *s = &socks[id];

	if (len > LOCAL_NAME_MAX)
		return -EINVAL;
	if (s->type == SOCK_DGRAM) {
		if (len) {
			int t = named(name, len);
			if (t == NONE)
				return -ENOENT;
			if (socks[t].type != SOCK_DGRAM)
				return -EPROTOTYPE;
		}
		memcpy(s->dst, name, len);
		s->dstlen = len;
		return 0;
	}
	if (s->listening)
		return -EINVAL;
	if (s->peer != NONE || s->hangup)
		return -EISCONN;
	if (!len)
		return -EINVAL;
	int l = named(name, len);
	if (l == NONE)
		return -ENOENT;
	if (socks[l].type != s->type)
		return -EPROTOTYPE;
	if (!socks[l].listening)
		return -ECONNREFUSED;
	take_cred(s, req->token);
	if (!queue_full(&socks[l])) {
		long r = connect_now(id, l);
		progress();
		return r;
	}
	if (req->w[0] & MSG_DONTWAIT)
		return -EAGAIN;
	struct waiting *w = malloc(sizeof(*w));
	if (!w)
		return -ENOMEM;
	*w = (struct waiting){ .token = req->token, .client = id, .client_gen = s->gen };
	enqueue(&socks[l].connectors, w);
	progress();
	return SERVER_DEFER;
}

static long sock_setopt(struct sock *s, uint64_t level, uint64_t opt)
{
	if (level != SOL_SOCKET)
		return -ENOPROTOOPT;
	switch (opt) {
	case SO_REUSEADDR:
	case SO_KEEPALIVE:
	case SO_PASSCRED:
	case SO_RCVBUF:
	case SO_SNDBUF:
	case SO_RCVTIMEO:
	case SO_SNDTIMEO:
		return 0;               /* (taken, and nothing to do) */
	}
	return -ENOPROTOOPT;
}

static long sock_getopt(struct sock *s, uint64_t level, uint64_t opt, struct ipc_msg *reply)
{
	if (level != SOL_SOCKET)
		return -ENOPROTOOPT;
	switch (opt) {
	case SO_TYPE: reply->w[1] = s->type; return 0;
	case SO_DOMAIN: reply->w[1] = AF_UNIX; return 0;
	case SO_PROTOCOL: reply->w[1] = 0; return 0;
	case SO_ERROR: reply->w[1] = 0; return 0;
	case SO_ACCEPTCONN: reply->w[1] = s->listening; return 0;
	case SO_RCVBUF:
	case SO_SNDBUF: reply->w[1] = BUF_SIZE; return 0;
	case SO_PEERCRED: {
		if (s->peer == NONE)
			return -ENOTCONN;
		struct sock *p = &socks[s->peer];
		reply->w[1] = p->pid;
		reply->w[2] = p->uid;
		reply->w[3] = p->gid;
		return 0;
	}
	}
	return -ENOPROTOOPT;
}

static long sock_request(int id, struct ipc_msg *req, const char *data, struct ipc_msg *reply)
{
	static struct io_stat st = { .mode = S_IFSOCK | 0777, .blksize = BUF_SIZE };
	struct sock *s = &socks[id];
	size_t len = req->rlen;

	switch (IPC_LABEL(req->tag)) {
	case LOCAL_PAIR:
		return pair(id, req, reply);
	case SOCK_BIND:
		return do_bind(s, data, len);
	case SOCK_CONNECT:
		return do_connect(id, req, data, len);
	case SOCK_LISTEN:
		if (s->type == SOCK_DGRAM)
			return -EOPNOTSUPP;
		if (!s->bound || s->peer != NONE || s->hangup)
			return -EINVAL;
		s->listening = true;
		s->backlog = req->w[0] < 1 ? 1 : req->w[0] > MAX_BACKLOG ? MAX_BACKLOG : req->w[0];
		progress();
		return 0;
	case SOCK_ACCEPT:
		if (!s->listening)
			return -EINVAL;
		return wait_on(&s->acceptors, req, req->w[0], 0, NULL, 0, NULL);
	case SOCK_SEND: {
		size_t namelen = req->w[1];
		if (namelen > LOCAL_NAME_MAX || namelen > len)
			return -EINVAL;
		return wait_on(&s->senders, req, req->w[0], len - namelen, data, namelen,
			       data + namelen);
	}
	case FILE_WRITE:
		return wait_on(&s->senders, req, req->w[2] & IO_NOWAIT ? MSG_DONTWAIT : 0, len,
			       NULL, 0, data);
	case SOCK_RECV:
	case FILE_READ: {
		bool sock = IPC_LABEL(req->tag) == SOCK_RECV;
		size_t want = req->w[1] < IPC_MAX_BULK ? req->w[1] : IPC_MAX_BULK;
		uint64_t flags = sock ? req->w[0] : req->w[2] & IO_NOWAIT ? MSG_DONTWAIT : 0;
		return wait_on(&s->readers, req, flags, want, NULL, 0, NULL);
	}
	case SOCK_SHUTDOWN:
		if (s->peer == NONE && !s->hangup && s->type != SOCK_DGRAM)
			return -ENOTCONN;
		if (req->w[0] == SHUT_RD || req->w[0] == SHUT_RDWR)
			s->shut_rd = true;
		if (req->w[0] == SHUT_WR || req->w[0] == SHUT_RDWR)
			s->shut_wr = true;
		progress();
		return 0;
	case SOCK_NAME: {
		struct sock *n = s;
		if (req->w[0]) {
			if (s->type == SOCK_DGRAM && s->dstlen) {
				reply->sbuf = s->dst;
				reply->slen = s->dstlen;
				return 0;
			}
			if (s->peer == NONE)
				return -ENOTCONN;
			n = &socks[s->peer];
		}
		reply->sbuf = n->name;
		reply->slen = n->namelen;
		return 0;
	}
	case SOCK_SETOPT:
		return sock_setopt(s, req->w[0], req->w[1]);
	case SOCK_GETOPT:
		return sock_getopt(s, req->w[0], req->w[1], reply);
	case FILE_POLL:
		return server_poll(&s->watch, req, ready(id));
	case FILE_STAT:
		reply->sbuf = &st;
		reply->slen = sizeof(st);
		return 0;
	case FILE_DUP:
		s->refs++;
		return 0;
	case FILE_CLOSE:
		if (--s->refs <= 0) {
			destroy(id);
			progress();
		}
		return 0;
	case FILE_IOCTL:
		return -ENOTTY;
	default:
		return -ENOSYS;
	}
}

/* Badges: BADGE_SERVICE, or a socket (see badge()). */
static long request(struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	if (req->badge == BADGE_SERVICE)
		return IPC_LABEL(req->tag) == LOCAL_SOCKET ? new_socket(req, reply) : -ENOSYS;
	uint32_t low = req->badge;
	uint64_t id = low - 2;
	if (low < 2 || id >= MAX_SOCKS || !socks[id].used || socks[id].refs <= 0 ||
	    req->badge != badge(id))
		return -EBADF;
	return sock_request(id, req, buf, reply);
}

int main(void)
{
	static char buf[IPC_MAX_BULK];

	endpoint = sys_endpoint_create();
	if (endpoint < 0 || server_announce(endpoint) < 0)
		return 1;
	server_run(endpoint, buf, sizeof(buf), request);
}
