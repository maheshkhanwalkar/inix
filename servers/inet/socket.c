/*
 * Sockets: the requests on them, the requests that wait, and the
 * datagram protocols (UDP, and ICMP echo for ping).
 *
 * A socket is a slot in the socket table; handles to it are badged with
 * its index and a generation that changes each time the slot is reused.
 * A request that cannot be answered yet (receiving with nothing to
 * receive, sending into a full TCP buffer, accepting, connecting)
 * waits in one of the socket's queues and is answered by so_wakeup(),
 * which the protocols call whenever something changes.
 *
 * Received data is taken only once the reply carrying it has reached
 * the caller, so a caller interrupted by a signal loses nothing.
 *
 * Processes that die do not close their files.  So we note who uses
 * each socket, and close a socket once every process we saw use it is
 * gone (so_collect, every second).
 */
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <netinet/tcp.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/sys.h>
#include "inet.h"

#define DGRAM_QUEUE  (64 * 1024)        /* bytes of datagrams kept for a socket */
#define UDP_MAXDATA  (1500 - 20 - 8)
#define EPHEMERAL_LO 49152

struct socket *sockets[MAX_SOCKETS];
static uint32_t generations[MAX_SOCKETS];

enum { W_READ, W_WRITE, W_ACCEPT, W_CONNECT };

struct waiter {
	struct waiter *next;
	uint64_t token;
	int flags;                      /* MSG_* */
	bool file;                      /* FILE_READ or FILE_WRITE */
	size_t len;                     /* read: most bytes; write: bytes in data */
	uint64_t deadline;              /* ms; 0: none */
	uint8_t data[];                 /* write: what to send */
};

/* ----------------------------------------------------------- the table */

/* A free slot in the table, or -1. */
static int free_slot(void)
{
	for (int i = 0; i < MAX_SOCKETS; i++)
		if (!sockets[i])
			return i;
	/* Full: a connection waiting out TIME_WAIT may give up its slot. */
	for (int i = 0; i < MAX_SOCKETS; i++) {
		if (sockets[i]->closed && tcp_state(sockets[i]) == TCPS_TIME_WAIT) {
			so_free(sockets[i]);
			return i;
		}
	}
	return -1;
}

struct socket *so_alloc(int type, int proto)
{
	int i = free_slot();
	struct socket *so = i < 0 ? NULL : calloc(1, sizeof(*so));
	if (!so)
		return NULL;
	so->index = i;
	so->gen = ++generations[i] & 0xffffff;
	so->type = type;
	so->proto = proto;
	so->dq_tail = &so->dq;
	so->accq_tail = &so->accq;
	sockets[i] = so;
	return so;
}

uint64_t so_badge(const struct socket *so)
{
	return 2 + so->index + ((uint64_t)so->gen << 16);
}

uint64_t so_addrword(in_addr_t addr, uint16_t port)
{
	return addr | (uint64_t)htons(port) << 32;
}

static void reply_now(uint64_t token, long result)
{
	struct ipc_msg m = { .w = { result } };
	ipc_reply(token, &m);
}

static void fail_all(struct waiter **q, long err)
{
	struct waiter *w;
	while ((w = *q)) {
		*q = w->next;
		reply_now(w->token, err);
		free(w);
	}
}

/* Take a connection off its listener's queue (or just out of its count). */
static void unlisten(struct socket *so)
{
	struct socket *l = so->listener;
	if (!l)
		return;
	for (struct socket **pp = &l->accq; *pp; pp = &(*pp)->accq_next) {
		if (*pp == so) {
			*pp = so->accq_next;
			if (!*pp)
				l->accq_tail = pp;
			break;
		}
	}
	l->pending--;
	so->listener = NULL;
}

void so_free(struct socket *so)
{
	fail_all(&so->readers, -EBADF);
	fail_all(&so->writers, -EBADF);
	fail_all(&so->acceptors, -EBADF);
	fail_all(&so->connector, -EBADF);
	unlisten(so);
	struct dgram *d;
	while ((d = so->dq)) {
		so->dq = d->next;
		free(d);
	}
	if (so->tcb)
		tcp_free(so);
	sockets[so->index] = NULL;
	free(so);
}

/* The last reference is gone. */
static void so_close(struct socket *so)
{
	so->closed = true;
	fail_all(&so->readers, -EBADF);
	fail_all(&so->writers, -EBADF);
	fail_all(&so->acceptors, -EBADF);
	fail_all(&so->connector, -EBADF);
	if (so->type == SOCK_STREAM) {
		/* Connections nobody accepted go with their listener. */
		for (int i = 0; i < MAX_SOCKETS; i++) {
			struct socket *c = sockets[i];
			if (c && c->listener == so)
				tcp_detach(c);  /* resets it, and frees it */
		}
		tcp_detach(so);         /* frees it when TCP is done */
	} else {
		so_free(so);
	}
}

/*
 * Is the port taken?  For bind, by a socket that would get the same
 * packets: TCP connections do not count (a new listener may take the
 * port of a closed one).  For a new ephemeral port, by anything.
 */
static bool port_used(int proto, uint16_t port, in_addr_t addr, bool any)
{
	for (int i = 0; i < MAX_SOCKETS; i++) {
		struct socket *s = sockets[i];
		if (!s || s->proto != proto || !s->bound || s->lport != port)
			continue;
		if (s->laddr && addr && s->laddr != addr)
			continue;
		if (any || proto != IPPROTO_TCP || tcp_state(s) <= TCPS_LISTEN)
			return true;
	}
	return false;
}

uint16_t so_ephemeral_port(int proto)
{
	static uint16_t next;
	if (!next) {
		sys_getrandom(&next, sizeof(next));
		next = EPHEMERAL_LO + next % (65536 - EPHEMERAL_LO);
	}
	for (int n = 0; n < 65536 - EPHEMERAL_LO; n++) {
		uint16_t port = next;
		next = next == 65535 ? EPHEMERAL_LO : next + 1;
		if (!port_used(proto, port, 0, true))
			return port;
	}
	return 0;
}

static int bind_ephemeral(struct socket *so)
{
	if (so->bound)
		return 0;
	if (!(so->lport = so_ephemeral_port(so->proto)))
		return -EADDRINUSE;
	so->bound = true;
	return 0;
}

long so_create(int type, int proto, uint32_t uid, int32_t pid, int endpoint,
	       struct ipc_msg *reply)
{
	if (type == SOCK_STREAM && (proto == 0 || proto == IPPROTO_TCP))
		proto = IPPROTO_TCP;
	else if (type == SOCK_DGRAM && (proto == 0 || proto == IPPROTO_UDP))
		proto = IPPROTO_UDP;
	else if (type == SOCK_DGRAM && proto == IPPROTO_ICMP)
		;
	else
		return type == SOCK_STREAM || type == SOCK_DGRAM ? -EPROTONOSUPPORT : -EPROTOTYPE;

	struct socket *so = so_alloc(type, proto);
	if (!so)
		return -ENFILE;
	int h = sys_handle_dup(endpoint, so_badge(so));
	if (h < 0) {
		so_free(so);
		return h;
	}
	so->refs = 1;
	so->uid = uid;
	so->holders[0] = pid;
	reply->tag = IPC_TAG_HANDLE;
	reply->w[3] = h;
	return 0;
}

/* ------------------------------------------------------------- holders */

void so_note_holder(struct socket *so, int32_t pid)
{
	int free_slot = -1;
	for (int i = 0; i < MAX_HOLDERS; i++) {
		if (so->holders[i] == pid)
			return;
		if (!so->holders[i] && free_slot < 0)
			free_slot = i;
	}
	if (free_slot < 0) {
		/* Full: make room from the dead. */
		for (int i = 0; i < MAX_HOLDERS; i++)
			if (sys_kill(so->holders[i], 0) == -ESRCH)
				free_slot = i;
		if (free_slot < 0)
			return;
	}
	so->holders[free_slot] = pid;
}

void so_collect(void)
{
	for (int i = 0; i < MAX_SOCKETS; i++) {
		struct socket *so = sockets[i];
		if (!so || so->closed)
			continue;
		bool alive = false;
		for (int j = 0; j < MAX_HOLDERS; j++) {
			if (so->holders[j] && sys_kill(so->holders[j], 0) == -ESRCH)
				so->holders[j] = 0;
			alive |= so->holders[j] != 0;
		}
		if (!alive) {
			so->refs = 0;
			so_close(so);
		}
	}
}

/* Callers that died while waiting: forget their requests. */
static void prune_queue(struct waiter **q)
{
	struct ucred cr;
	while (*q) {
		struct waiter *w = *q;
		if (sys_ipc_cred(w->token, &cr) < 0) {
			*q = w->next;
			free(w);
		} else {
			q = &w->next;
		}
	}
}

void so_prune(void)
{
	for (int i = 0; i < MAX_SOCKETS; i++) {
		struct socket *so = sockets[i];
		if (so) {
			prune_queue(&so->readers);
			prune_queue(&so->writers);
			prune_queue(&so->acceptors);
			prune_queue(&so->connector);
		}
	}
}

/* ------------------------------------------------------------- waiting */

static struct waiter *wait_on(struct waiter **q, uint64_t token, int flags, bool file,
			      size_t len, const void *data, uint64_t timeout)
{
	struct waiter *w = malloc(sizeof(*w) + (data ? len : 0));
	if (!w)
		return NULL;
	*w = (struct waiter){ .token = token, .flags = flags, .file = file, .len = len,
			      .deadline = timeout ? now_ms + timeout : 0 };
	if (data)
		memcpy(w->data, data, len);
	while (*q)
		q = &(*q)->next;
	*q = w;
	return w;
}

static struct waiter *dequeue(struct waiter **q)
{
	struct waiter *w = *q;
	*q = w->next;
	return w;
}

/* Expired timeouts (SO_RCVTIMEO, SO_SNDTIMEO) answer EAGAIN. */
static void expire(struct waiter **q)
{
	while (*q) {
		struct waiter *w = *q;
		if (w->deadline && w->deadline <= now_ms) {
			*q = w->next;
			reply_now(w->token, -EAGAIN);
			free(w);
		} else {
			q = &w->next;
		}
	}
}

void so_tick(void)
{
	for (int i = 0; i < MAX_SOCKETS; i++) {
		struct socket *so = sockets[i];
		if (so) {
			expire(&so->readers);
			expire(&so->writers);
			expire(&so->acceptors);
		}
	}
}

/* ------------------------------------------------------------ receiving */

static uint8_t outbuf[IPC_MAX_BULK];

/*
 * Try to receive for a request: fills *reply and returns true, or false
 * if the request must wait.  'consumed' is set to what to take once the
 * reply is delivered (see so_received).
 */
static bool try_recv(struct socket *so, int flags, size_t len, struct ipc_msg *reply,
		     size_t *consumed)
{
	*consumed = 0;
	if (len > sizeof(outbuf))
		len = sizeof(outbuf);
	if (so->type == SOCK_STREAM) {
		long n = tcp_read(so, outbuf, len, true, flags & MSG_WAITALL);
		if (n == -EAGAIN && !(flags & MSG_DONTWAIT))
			return false;
		if (n > 0 && so->rd_shut)
			n = 0;
		reply->w[0] = n;
		reply->w[1] = so_addrword(so->faddr, so->fport);
		if (n > 0) {
			reply->sbuf = outbuf;
			reply->slen = n;
			*consumed = flags & MSG_PEEK ? 0 : n;
		}
		return true;
	}
	struct dgram *d = so->dq;
	if (!d) {
		long r = so->error ? so->error : so->rd_shut ? 0 : -EAGAIN;
		if (r == -EAGAIN && !(flags & MSG_DONTWAIT))
			return false;
		so->error = 0;
		reply->w[0] = r;
		return true;
	}
	size_t n = d->len < len ? d->len : len;     /* (the rest of it is lost) */
	memcpy(outbuf, d->data, n);
	reply->w[0] = n;
	reply->w[1] = d->from;
	reply->sbuf = outbuf;
	reply->slen = n;
	*consumed = flags & MSG_PEEK ? 0 : 1;
	return true;
}

/* The reply went through: take what it carried. */
static void so_received(struct socket *so, size_t consumed)
{
	if (!consumed)
		return;
	if (so->type == SOCK_STREAM) {
		tcp_read(so, NULL, consumed, false, false);
		return;
	}
	struct dgram *d = so->dq;
	if (!(so->dq = d->next))
		so->dq_tail = &so->dq;
	so->dq_bytes -= d->len;
	free(d);
}

/* ---------------------------------------------------------------- sending */

/* A datagram to dst (address word); returns its length or -errno. */
static long send_dgram(struct socket *so, uint64_t dst, const uint8_t *data, size_t len)
{
	in_addr_t addr = (in_addr_t)dst;
	uint16_t port = ntohs(dst >> 32);

	if (so->wr_shut)
		return -EPIPE;
	if (!dst) {
		if (!so->connected)
			return -EDESTADDRREQ;
		addr = so->faddr;
		port = so->fport;
	} else if (so->connected) {
		return -EISCONN;
	}
	if (!addr)
		addr = htonl(INADDR_LOOPBACK);
	if (ip_broadcast(addr) && !so->broadcast)
		return -EACCES;
	int err = bind_ephemeral(so);
	if (err)
		return err;
	in_addr_t src = so->laddr ? so->laddr : ip_source(addr);
	if (!src && addr != INADDR_BROADCAST)
		return -ENETUNREACH;

	if (so->proto == IPPROTO_UDP) {
		if (!port)
			return -EINVAL;
		if (len > UDP_MAXDATA)
			return -EMSGSIZE;
		err = udp_output(src, so->lport, addr, port, data, len, NULL);
		return err ? err : (long)len;
	}

	/* Ping: an echo request, with our "port" as its identifier. */
	struct icmp_hdr ic;
	if (len < sizeof(ic) || len > UDP_MAXDATA)
		return len < sizeof(ic) ? -EINVAL : -EMSGSIZE;
	memcpy(&ic, data, sizeof(ic));
	if (ic.type != ICMP_ECHO || ic.code != 0)
		return -EINVAL;
	struct pkt *p = pkt_alloc();
	if (!p)
		return -ENOBUFS;
	struct icmp_hdr *h = memcpy(pkt_push(p, len), data, len);
	h->id = htons(so->lport);
	h->sum = 0;
	h->sum = cksum_fold(cksum_add(0, p->data, len));
	err = ip_output(p, src, addr, IPPROTO_ICMP, NULL);
	return err ? err : (long)len;
}

/* --------------------------------------------------------- waking up */

static void accept_one(struct socket *l, uint64_t token, struct ipc_msg *reply);

void so_wakeup(struct socket *so)
{
	struct ipc_msg m;

	/* Connecting: done when established, or when it failed. */
	if (so->connector) {
		int st = tcp_state(so);
		if (st != TCPS_SYN_SENT) {
			struct waiter *w = dequeue(&so->connector);
			long r = st >= TCPS_ESTABLISHED ? 0 : so->error ? so->error : -ECONNREFUSED;
			if (r)
				so->error = 0;
			reply_now(w->token, r);
			free(w);
		}
	}
	while (so->acceptors && so->accq) {
		struct waiter *w = dequeue(&so->acceptors);
		m = (struct ipc_msg){ 0 };
		accept_one(so, w->token, &m);
		ipc_reply(w->token, &m);
		if (m.tag & IPC_TAG_HANDLE)
			sys_handle_close(m.w[3]);       /* (the caller has its copy) */
		free(w);
	}
	while (so->readers) {
		struct waiter *w = so->readers;
		size_t consumed;
		m = (struct ipc_msg){ 0 };
		if (!try_recv(so, w->flags, w->len, &m, &consumed))
			break;
		dequeue(&so->readers);
		if (ipc_reply(w->token, &m) == 0)
			so_received(so, consumed);
		free(w);
	}
	while (so->writers) {
		struct waiter *w = so->writers;
		long r = tcp_write(so, w->data, w->len, false);
		if (r == -EAGAIN)
			break;
		dequeue(&so->writers);
		reply_now(w->token, r);
		free(w);
	}
}

/* ------------------------------------------------------------- requests */

static long so_bind(struct socket *so, uint64_t word)
{
	in_addr_t addr = (in_addr_t)word;
	uint16_t port = ntohs(word >> 32);

	if (so->bound)
		return -EINVAL;
	if (addr && !ip_ours(addr) && !(so->proto == IPPROTO_UDP && ip_broadcast(addr)))
		return -EADDRNOTAVAIL;
	if (port && port < 1024 && caller_uid != 0)
		return -EACCES;
	if (!port)
		port = so_ephemeral_port(so->proto);
	if (!port || port_used(so->proto, port, addr, false))
		return -EADDRINUSE;
	so->laddr = addr;
	so->lport = port;
	so->bound = true;
	return 0;
}

static long so_connect(struct socket *so, uint64_t word, uint64_t token, bool *deferred)
{
	in_addr_t addr = (in_addr_t)word;
	uint16_t port = ntohs(word >> 32);

	if (so->type == SOCK_DGRAM) {
		if (!word) {                    /* AF_UNSPEC: dissolve the association */
			so->connected = false;
			return 0;
		}
		int err = bind_ephemeral(so);
		if (err)
			return err;
		so->faddr = addr ? addr : htonl(INADDR_LOOPBACK);
		so->fport = port;
		so->connected = true;
		return 0;
	}
	int st = tcp_state(so);
	if (st == TCPS_LISTEN)
		return -EINVAL;
	if (so->connector || st == TCPS_SYN_SENT)
		return -EALREADY;
	if (st != TCPS_CLOSED || so->connected)
		return -EISCONN;
	if (!port)
		return -ECONNREFUSED;
	so->faddr = addr ? addr : htonl(INADDR_LOOPBACK);
	so->fport = port;
	if (!so->laddr && !(so->laddr = ip_source(so->faddr)))
		return -ENETUNREACH;
	int err = bind_ephemeral(so);
	if (err || (err = tcp_connect(so)))
		return err;
	so->connected = true;
	if (!wait_on(&so->connector, token, 0, false, 0, NULL, 0))
		return -ENOMEM;
	*deferred = true;
	return 0;
}

static void accept_one(struct socket *l, uint64_t token, struct ipc_msg *reply)
{
	struct socket *c = l->accq;
	struct ucred cr;
	int32_t pid = sys_ipc_cred(token, &cr);

	int h = sys_handle_dup(endpoint, so_badge(c));
	if (h < 0) {
		reply->w[0] = h;
		return;
	}
	unlisten(c);
	c->closed = false;
	c->refs = 1;
	c->uid = pid > 0 ? cr.uid : l->uid;
	c->holders[0] = pid > 0 ? pid : 0;
	if (!c->holders[0])
		memcpy(c->holders, l->holders, sizeof(c->holders));
	reply->tag = IPC_TAG_HANDLE;
	reply->w[0] = 0;
	reply->w[1] = so_addrword(c->faddr, c->fport);
	reply->w[3] = h;
}

static long so_setopt(struct socket *so, uint64_t level, uint64_t opt, uint64_t val)
{
	uint64_t ms = (val + 999) / 1000;
	if (level == SOL_SOCKET) {
		switch (opt) {
		case SO_RCVTIMEO: so->rcvtimeo = ms; return 0;
		case SO_SNDTIMEO: so->sndtimeo = ms; return 0;
		case SO_BROADCAST: so->broadcast = val != 0; return 0;
		case SO_REUSEADDR:
		case SO_KEEPALIVE:
		case SO_RCVBUF:
		case SO_SNDBUF:
			return 0;               /* accepted, not used */
		}
	} else if (level == IPPROTO_TCP && opt == TCP_NODELAY && so->type == SOCK_STREAM) {
		so->nodelay = val != 0;
		return 0;
	}
	return -ENOPROTOOPT;
}

static long so_getopt(struct socket *so, uint64_t level, uint64_t opt, uint64_t *val)
{
	if (level == SOL_SOCKET) {
		switch (opt) {
		case SO_ERROR: *val = -so->error; so->error = 0; return 0;
		case SO_TYPE: *val = so->type; return 0;
		case SO_RCVTIMEO: *val = so->rcvtimeo * 1000; return 0;
		case SO_SNDTIMEO: *val = so->sndtimeo * 1000; return 0;
		case SO_BROADCAST: *val = so->broadcast; return 0;
		case SO_REUSEADDR: *val = 1; return 0;
		case SO_KEEPALIVE: *val = 0; return 0;
		case SO_RCVBUF:
		case SO_SNDBUF: *val = so->type == SOCK_STREAM ? 65536 : DGRAM_QUEUE; return 0;
		}
	} else if (level == IPPROTO_TCP && opt == TCP_NODELAY && so->type == SOCK_STREAM) {
		*val = so->nodelay;
		return 0;
	}
	return -ENOPROTOOPT;
}

long so_request(struct socket *so, const struct ipc_msg *req, const uint8_t *data,
		struct ipc_msg *reply, uint64_t token, bool *deferred)
{
	bool stream = so->type == SOCK_STREAM;
	uint32_t label = IPC_LABEL(req->tag);
	int flags = 0;
	size_t len;

	*deferred = false;
	switch (label) {
	case FILE_READ:
	case SOCK_RECV: {
		bool file = label == FILE_READ;
		flags = file ? 0 : (int)req->w[0];
		len = req->w[1];
		if (stream && tcp_state(so) == TCPS_LISTEN)
			return -EINVAL;
		if (so->readers && !(flags & MSG_DONTWAIT)) {
			/* Behind the others. */
		} else {
			size_t consumed;
			if (try_recv(so, flags, len, reply, &consumed)) {
				so_received(so, consumed);
				return reply->w[0];
			}
		}
		if (!wait_on(&so->readers, token, flags, file, len, NULL, so->rcvtimeo))
			return -ENOMEM;
		*deferred = true;
		return 0;
	}
	case FILE_WRITE:
	case SOCK_SEND: {
		flags = label == SOCK_SEND ? (int)req->w[0] : 0;
		len = req->rlen;
		if (!stream)
			return send_dgram(so, label == SOCK_SEND ? req->w[1] : 0, data, len);
		if (!so->writers) {
			long r = tcp_write(so, data, len, flags & MSG_DONTWAIT);
			if (r != -EAGAIN || (flags & MSG_DONTWAIT))
				return r;
		}
		if (!wait_on(&so->writers, token, flags, label == FILE_WRITE, len, data,
			     so->sndtimeo))
			return -ENOMEM;
		*deferred = true;
		return 0;
	}
	case FILE_STAT: {
		static struct stat st = { .st_mode = S_IFSOCK | 0666, .st_blksize = 1460 };
		reply->sbuf = &st;
		reply->slen = sizeof(st);
		return 0;
	}
	case FILE_DUP:
		so->refs++;
		return 0;
	case FILE_CLOSE:
		if (--so->refs <= 0)
			so_close(so);
		return 0;
	case FILE_IOCTL:
		return -ENOTTY;
	case SOCK_BIND:
		return so_bind(so, req->w[0]);
	case SOCK_CONNECT:
		return so_connect(so, req->w[0], token, deferred);
	case SOCK_LISTEN: {
		if (!stream)
			return -EOPNOTSUPP;
		int st = tcp_state(so);
		if (st != TCPS_CLOSED && st != TCPS_LISTEN)
			return -EISCONN;
		long b = (long)req->w[0];
		so->backlog = b < 1 ? 1 : b > SOMAXCONN ? SOMAXCONN : b;
		int err = bind_ephemeral(so);
		return err ? err : tcp_listen(so);
	}
	case SOCK_ACCEPT:
		if (!stream)
			return -EOPNOTSUPP;
		if (tcp_state(so) != TCPS_LISTEN)
			return -EINVAL;
		if (so->accq && !so->acceptors) {
			accept_one(so, token, reply);
			return reply->w[0];
		}
		if (!wait_on(&so->acceptors, token, 0, false, 0, NULL, so->rcvtimeo))
			return -ENOMEM;
		*deferred = true;
		return 0;
	case SOCK_SHUTDOWN: {
		uint64_t how = req->w[0];
		if (how > SHUT_RDWR)
			return -EINVAL;
		if (stream && tcp_state(so) < TCPS_SYN_SENT)
			return -ENOTCONN;
		if (how != SHUT_WR)
			so->rd_shut = true;
		if (how != SHUT_RD) {
			so->wr_shut = true;
			if (stream)
				tcp_usrclosed(so);
		}
		so_wakeup(so);
		return 0;
	}
	case SOCK_NAME:
		if (req->w[0]) {
			if (!so->connected || (stream && tcp_state(so) < TCPS_ESTABLISHED))
				return -ENOTCONN;
			reply->w[1] = so_addrword(so->faddr, so->fport);
		} else {
			reply->w[1] = so_addrword(so->laddr, so->lport);
		}
		return 0;
	case SOCK_SETOPT:
		return so_setopt(so, req->w[0], req->w[1], req->w[2]);
	case SOCK_GETOPT:
		return so_getopt(so, req->w[0], req->w[1], &reply->w[1]);
	default:
		return -ENOSYS;
	}
}

long so_list(uint64_t index, struct ipc_msg *reply, struct inet_sockinfo *si)
{
	for (uint64_t i = index; i < MAX_SOCKETS; i++) {
		struct socket *so = sockets[i];
		if (!so)
			continue;
		*si = (struct inet_sockinfo){
			.type = so->type, .protocol = so->proto, .uid = so->uid,
			.state = so->type == SOCK_STREAM ? tcp_state(so) : 0,
			.laddr = so->laddr, .faddr = so->faddr,
			.lport = htons(so->lport), .fport = htons(so->fport),
			.recvq = so->type == SOCK_STREAM ? tcp_readable(so) : so->dq_bytes,
			.sendq = so->type == SOCK_STREAM ? tcp_unsent(so) : 0,
		};
		reply->w[1] = i + 1;
		reply->sbuf = si;
		reply->slen = sizeof(*si);
		return 0;
	}
	return -ENOENT;
}

/* ---------------------------------------------------- datagram delivery */

static void deliver(struct socket *so, uint64_t from, const uint8_t *data, size_t len)
{
	if (so->rd_shut || so->dq_bytes + len > DGRAM_QUEUE)
		return;
	struct dgram *d = malloc(sizeof(*d) + len);
	if (!d)
		return;
	d->next = NULL;
	d->from = from;
	d->len = len;
	memcpy(d->data, data, len);
	*so->dq_tail = d;
	so->dq_tail = &d->next;
	so->dq_bytes += len;
	so_wakeup(so);
}

void udp_input(struct netif *ifp, const struct ip_hdr *ip, uint8_t *data, size_t len)
{
	struct udp_hdr *uh = (struct udp_hdr *)data;
	size_t ulen;

	if (len < sizeof(*uh) || (ulen = ntohs(uh->len)) < sizeof(*uh) || ulen > len)
		return;
	if (uh->sum && cksum_fold(cksum_add(cksum_pseudo(ip->src, ip->dst, IPPROTO_UDP, ulen),
					    data, ulen)) != 0)
		return;
	uint16_t sport = ntohs(uh->sport), dport = ntohs(uh->dport);
	uint8_t *payload = data + sizeof(*uh);
	size_t plen = ulen - sizeof(*uh);

	if (dport == 68 && ifp->dhcp) {
		dhcp_input(ifp, payload, plen);
		return;
	}
	bool bcast = ip_broadcast(ip->dst), delivered = false;
	for (int i = 0; i < MAX_SOCKETS; i++) {
		struct socket *so = sockets[i];
		if (!so || so->proto != IPPROTO_UDP || !so->bound || so->lport != dport)
			continue;
		if (so->laddr && so->laddr != ip->dst && !bcast)
			continue;
		if (so->connected && (so->faddr != ip->src || so->fport != sport))
			continue;
		if (bcast && !so->broadcast && so->laddr != INADDR_BROADCAST && so->laddr)
			continue;
		deliver(so, so_addrword(ip->src, sport), payload, plen);
		delivered = true;
		if (!bcast)
			break;
	}
	if (!delivered && !bcast)
		icmp_error((const uint8_t *)ip, ntohs(ip->len), ICMP_UNREACH, ICMP_UNREACH_PORT);
}

int udp_output(in_addr_t src, uint16_t sport, in_addr_t dst, uint16_t dport,
	       const void *data, size_t len, struct netif *via)
{
	struct pkt *p = pkt_alloc();
	if (!p)
		return -ENOBUFS;
	memcpy(pkt_push(p, len), data, len);
	struct udp_hdr *uh = pkt_push(p, sizeof(*uh));
	*uh = (struct udp_hdr){ .sport = htons(sport), .dport = htons(dport),
				.len = htons(p->len) };
	uint16_t sum = cksum_fold(cksum_add(cksum_pseudo(src, dst, IPPROTO_UDP, p->len),
					    p->data, p->len));
	uh->sum = sum ? sum : 0xffff;
	return ip_output(p, src, dst, IPPROTO_UDP, via);
}

void icmp_echo_input(const struct ip_hdr *ip, const uint8_t *data, size_t len)
{
	const struct icmp_hdr *ic = (const void *)data;
	for (int i = 0; i < MAX_SOCKETS; i++) {
		struct socket *so = sockets[i];
		if (so && so->proto == IPPROTO_ICMP && so->bound && so->lport == ntohs(ic->id) &&
		    (!so->connected || so->faddr == ip->src))
			deliver(so, so_addrword(ip->src, 0), data, len);
	}
}

void so_icmp_error(uint8_t proto, in_addr_t dst, uint16_t sport, uint16_t dport, int err)
{
	for (int i = 0; i < MAX_SOCKETS; i++) {
		struct socket *so = sockets[i];
		if (!so || so->proto != proto || so->lport != sport || so->faddr != dst ||
		    so->fport != dport)
			continue;
		if (proto == IPPROTO_TCP) {
			tcp_icmp_error(so, err);
		} else if (so->connected) {
			so->error = err;        /* the next receive reports it */
			so_wakeup(so);
		}
		return;
	}
}
