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
#include <sys/epoll.h>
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

struct socket *so_alloc(int type, int proto, int family)
{
	int i = free_slot();
	struct socket *so = i < 0 ? NULL : calloc(1, sizeof(*so));
	if (!so)
		return NULL;
	so->index = i;
	so->gen = ++generations[i] & 0xffffff;
	so->type = type;
	so->proto = proto;
	so->family = family;
	so->dq_tail = &so->dq;
	so->accq_tail = &so->accq;
	sockets[i] = so;
	return so;
}

uint64_t so_badge(const struct socket *so)
{
	return 2 + so->index + ((uint64_t)so->gen << 16);
}

/* ---------------------------------------------------------- addresses */

bool so_family_ok(const struct socket *so, const struct in6_addr *a)
{
	if (addr_is4(a))
		return so->family == AF_INET || !so->v6only;
	return so->family == AF_INET6;
}

struct netif *so_via(const struct socket *so)
{
	return so->scope ? if_byindex(so->scope) : NULL;
}

/* Link-local and link multicast addresses need an interface. */
static bool scoped(const struct in6_addr *a)
{
	return IN6_IS_ADDR_LINKLOCAL(a) || IN6_IS_ADDR_MC_LINKLOCAL(a);
}

/* An address as the protocol carries it, for the socket's family. */
static void put_addr(const struct socket *so, const struct in6_addr *a, uint16_t port,
		     uint32_t scope, void *words)
{
	struct inet_addr ia = { .addr = *a, .port = htons(port), .family = so->family,
				.scope = scoped(a) ? scope : 0 };
	memcpy(words, &ia, sizeof(ia));
}

/*
 * The address in a request (words), for this socket: 0, or -errno if it
 * is of another family.  The unspecified address of either family
 * becomes ::.
 */
static int get_addr(const struct socket *so, const void *words, struct inet_addr *a)
{
	memcpy(a, words, sizeof(*a));
	if (a->family != so->family)
		return a->family == AF_INET || a->family == AF_INET6 ? -EAFNOSUPPORT : -EINVAL;
	if (addr_is4(&a->addr)) {
		if (so->v6only)
			return -ENETUNREACH;
		if (addr_4(&a->addr) == INADDR_ANY)
			a->addr = in6addr_any;
	} else if (so->family == AF_INET) {
		return -EAFNOSUPPORT;
	}
	if (!scoped(&a->addr))
		a->scope = 0;
	else if (a->scope && !if_byindex(a->scope))
		return -ENXIO;
	return 0;
}

/* A destination: "any" means ourselves, as in BSD. */
static struct in6_addr dest(const struct socket *so, const struct in6_addr *a)
{
	if (!addr_unspec(a))
		return *a;
	return so->family == AF_INET ? addr_from4(htonl(INADDR_LOOPBACK)) : in6addr_loopback;
}

/* Could a socket bound to laddr (with the other properties) take IPv4, IPv6? */
static bool takes4(int family, bool v6only, const struct in6_addr *laddr)
{
	return (family == AF_INET || !v6only) && (addr_unspec(laddr) || addr_is4(laddr));
}

static bool takes6(int family, const struct in6_addr *laddr)
{
	return family == AF_INET6 && (addr_unspec(laddr) || !addr_is4(laddr));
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
	server_unwatch(&so->watch);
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
	server_unwatch(&so->watch);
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
 * Is the port taken?  For binding so to addr, by a socket that would get
 * some of the same packets: TCP connections do not count (a new listener
 * may take the port of a closed one).  For a new ephemeral port (so
 * NULL), by anything.
 */
static bool port_used(int proto, uint16_t port, const struct socket *so,
		      const struct in6_addr *addr)
{
	for (int i = 0; i < MAX_SOCKETS; i++) {
		struct socket *s = sockets[i];
		if (!s || s == so || s->proto != proto || !s->bound || s->lport != port)
			continue;
		if (!so)
			return true;
		bool both4 = takes4(s->family, s->v6only, &s->laddr) &&
			     takes4(so->family, so->v6only, addr);
		bool both6 = takes6(s->family, &s->laddr) && takes6(so->family, addr);
		if (!both4 && !both6)
			continue;
		if (!addr_unspec(&s->laddr) && !addr_unspec(addr) && !addr_eq(&s->laddr, addr))
			continue;
		if (proto != IPPROTO_TCP || tcp_state(s) <= TCPS_LISTEN)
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
		if (!port_used(proto, port, NULL, NULL))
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

/*
 * Has whom 'charged' says as many sockets as they may?  (Root of our
 * domain may have them all: the machine's, or a jail's in its own inet.)
 */
bool so_share_full(uint32_t charged, bool exempt)
{
	int held = 0;
	for (int i = 0; i < MAX_SOCKETS; i++)
		held += sockets[i] && sockets[i]->charged == charged;
	return held >= SHARE(MAX_SOCKETS) && !exempt;
}

long so_create(int type, int proto, int family, const struct cred *cr, int32_t pid,
	       int endpoint, struct ipc_msg *reply)
{
	if (family != AF_INET && family != AF_INET6)
		return -EAFNOSUPPORT;
	if (type == SOCK_STREAM && (proto == 0 || proto == IPPROTO_TCP))
		proto = IPPROTO_TCP;
	else if (type == SOCK_DGRAM && (proto == 0 || proto == IPPROTO_UDP))
		proto = IPPROTO_UDP;
	else if (type == SOCK_DGRAM && proto == (family == AF_INET ? IPPROTO_ICMP : IPPROTO_ICMPV6))
		;
	else
		return type == SOCK_STREAM || type == SOCK_DGRAM ? -EPROTONOSUPPORT : -EPROTOTYPE;

	if (so_share_full(cr->charged, caller_root))
		return -ENFILE;
	struct socket *so = so_alloc(type, proto, family);
	if (!so)
		return -ENFILE;
	so->charged = cr->charged;
	so->exempt = caller_root;
	so->v6only = proto == IPPROTO_ICMPV6;   /* (ICMPv6 is IPv6's alone) */
	int h = sys_handle_dup(endpoint, so_badge(so));
	if (h < 0) {
		so_free(so);
		return h;
	}
	so->refs = 1;
	so->uid = cr->uid;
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

/* Is the caller still waiting (not dead, nor interrupted to call again)? */
static bool alive(uint64_t token)
{
	struct cred cr;
	return sys_ipc_cred(token, &cr) >= 0;
}

/* Callers that died while waiting: forget their requests. */
static void prune_queue(struct waiter **q)
{
	while (*q) {
		struct waiter *w = *q;
		if (!alive(w->token)) {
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
		put_addr(so, &so->faddr, so->fport, so->scope, &reply->w[1]);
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
	memcpy(&reply->w[1], &d->from, sizeof(d->from));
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

/* A datagram to the address in words (NULL: the connected one); its length or -errno. */
static long send_dgram(struct socket *so, const void *words, const uint8_t *data, size_t len)
{
	struct inet_addr a = { .family = AF_UNSPEC };
	struct in6_addr dst;
	uint16_t port;
	uint32_t scope;
	int err;

	if (so->wr_shut)
		return -EPIPE;
	if (words)
		memcpy(&a, words, sizeof(a));
	if (a.family == AF_UNSPEC) {
		if (!so->connected)
			return -EDESTADDRREQ;
		dst = so->faddr;
		port = so->fport;
		scope = so->scope;
	} else if (so->connected) {
		return -EISCONN;
	} else {
		if ((err = get_addr(so, words, &a)))
			return err;
		dst = dest(so, &a.addr);
		port = ntohs(a.port);
		scope = a.scope;
	}
	if (!addr_unspec(&so->laddr) && addr_is4(&so->laddr) != addr_is4(&dst))
		return -ENETUNREACH;
	if (addr_is4(&dst) && ip4_broadcast(addr_4(&dst)) && !so->broadcast)
		return -EACCES;
	if ((err = bind_ephemeral(so)))
		return err;
	struct netif *via = scope ? if_byindex(scope) : NULL;
	struct in6_addr src = so->laddr;
	if (addr_unspec(&src) && !ip_source(&dst, via, &src))
		return -ENETUNREACH;
	if (len > PKT_SIZE - PKT_HEADROOM)
		return -EMSGSIZE;               /* (and what the link takes, ip_output checks) */

	if (so->proto == IPPROTO_UDP) {
		if (!port)
			return -EINVAL;
		err = udp_output(&src, so->lport, &dst, port, data, len, via);
		return err ? err : (long)len;
	}

	/* Ping: an echo request, with our "port" as its identifier. */
	bool v6 = so->proto == IPPROTO_ICMPV6;
	struct icmp_hdr ic;
	if (len < sizeof(ic))
		return -EINVAL;
	memcpy(&ic, data, sizeof(ic));
	if (ic.type != (v6 ? ICMP6_ECHO_REQUEST : ICMP_ECHO) || ic.code != 0)
		return -EINVAL;
	struct pkt *p = pkt_alloc();
	if (!p)
		return -ENOBUFS;
	struct icmp_hdr *h = memcpy(pkt_push(p, len), data, len);
	h->id = htons(so->lport);
	h->sum = 0;
	h->sum = cksum_fold(cksum_add(v6 ? cksum_pseudo(&src, &dst, so->proto, len) : 0,
				      p->data, len));
	err = ip_output(p, &src, &dst, so->proto, via);
	return err ? err : (long)len;
}

/* --------------------------------------------------------- waking up */

static void accept_one(struct socket *l, uint64_t token, struct ipc_msg *reply);

/*
 * What poll sees: whether a read (or accept) and a write would go
 * without waiting, an error, and the end.  Requests already waiting are
 * served first, so with readers queued it is not readable.
 */
static unsigned so_ready(struct socket *so)
{
	unsigned ev;
	if (so->type == SOCK_STREAM)
		ev = tcp_poll(so);
	else
		ev = (so->dq ? EPOLLIN : 0) | EPOLLOUT;
	if (so->error)
		ev |= EPOLLERR | EPOLLIN;
	if (so->rd_shut)
		ev |= EPOLLIN;
	if (so->readers || so->acceptors)
		ev &= ~EPOLLIN;
	return ev;
}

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
	/*
	 * (Callers gone take nothing: a connection or data given to a call
	 * that is to be made again would be lost or sent twice.)
	 */
	while (so->acceptors && so->accq) {
		struct waiter *w = dequeue(&so->acceptors);
		if (!alive(w->token)) {
			free(w);
			continue;
		}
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
		if (!alive(w->token)) {
			free(dequeue(&so->writers));
			continue;
		}
		long r = tcp_write(so, w->data, w->len, false);
		if (r == -EAGAIN)
			break;
		dequeue(&so->writers);
		reply_now(w->token, r);
		free(w);
	}
	if (so->watch.first)
		server_wake(&so->watch, so_ready(so));
}

/* ------------------------------------------------------------- requests */

static long so_bind(struct socket *so, const void *words)
{
	struct inet_addr a;
	int err = get_addr(so, words, &a);
	uint16_t port = ntohs(a.port);

	if (err)
		return err;
	if (so->bound)
		return -EINVAL;
	if (!addr_unspec(&a.addr) && !ip_ours(&a.addr) &&
	    !(so->proto == IPPROTO_UDP && ip_multicast(&a.addr)))
		return -EADDRNOTAVAIL;
	if (port && port < 1024 && caller_uid != 0)
		return -EACCES;
	if (!port)
		port = so_ephemeral_port(so->proto);
	if (!port || port_used(so->proto, port, so, &a.addr))
		return -EADDRINUSE;
	so->laddr = a.addr;
	so->scope = a.scope;
	so->lport = port;
	so->bound = true;
	return 0;
}

static long so_connect(struct socket *so, const void *words, uint64_t token, bool *deferred)
{
	struct inet_addr a;
	memcpy(&a, words, sizeof(a));
	if (a.family == AF_UNSPEC) {
		if (so->type != SOCK_DGRAM)
			return -EAFNOSUPPORT;
		so->connected = false;          /* dissolve the association */
		return 0;
	}
	int err = get_addr(so, words, &a);
	if (err)
		return err;
	struct in6_addr addr = dest(so, &a.addr);
	uint16_t port = ntohs(a.port);
	if (!addr_unspec(&so->laddr) && addr_is4(&so->laddr) != addr_is4(&addr))
		return -ENETUNREACH;

	if (so->type == SOCK_DGRAM) {
		if ((err = bind_ephemeral(so)))
			return err;
		so->faddr = addr;
		so->fport = port;
		so->scope = a.scope ? a.scope : so->scope;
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
	if (ip_multicast(&addr))
		return -ENETUNREACH;
	so->faddr = addr;
	so->fport = port;
	so->scope = a.scope ? a.scope : so->scope;
	if (addr_unspec(&so->laddr) && !ip_source(&so->faddr, so_via(so), &so->laddr))
		return -ENETUNREACH;
	if ((err = bind_ephemeral(so)) || (err = tcp_connect(so)))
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
	struct cred cr;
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
	static struct inet_addr peer;   /* (the reply is sent before the next) */
	put_addr(c, &c->faddr, c->fport, c->scope, &peer);
	reply->tag = IPC_TAG_HANDLE;
	reply->w[0] = 0;
	reply->w[3] = h;
	reply->sbuf = &peer;
	reply->slen = sizeof(peer);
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
	} else if (level == IPPROTO_IPV6 && opt == IPV6_V6ONLY && so->family == AF_INET6) {
		if (so->bound || so->proto == IPPROTO_ICMPV6)
			return -EINVAL;
		so->v6only = val != 0;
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
		case SO_DOMAIN: *val = so->family; return 0;
		case SO_PROTOCOL: *val = so->proto; return 0;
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
	} else if (level == IPPROTO_IPV6 && opt == IPV6_V6ONLY && so->family == AF_INET6) {
		*val = so->v6only;
		return 0;
	}
	return -ENOPROTOOPT;
}

long so_request(struct socket *so, struct ipc_msg *req, const uint8_t *data,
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
		flags = file ? (req->w[2] & IO_NOWAIT ? MSG_DONTWAIT : 0) : (int)req->w[0];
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
		flags = label == SOCK_SEND ? (int)req->w[0] : req->w[2] & IO_NOWAIT ? MSG_DONTWAIT : 0;
		len = req->rlen;
		if (!stream)
			return send_dgram(so, label == SOCK_SEND ? &req->w[1] : NULL, data, len);
		if (!so->writers) {
			long r = tcp_write(so, data, len, flags & MSG_DONTWAIT);
			if (r != -EAGAIN || (flags & MSG_DONTWAIT))
				return r;
		} else if (flags & MSG_DONTWAIT) {
			return -EAGAIN;         /* (behind the others) */
		}
		if (!wait_on(&so->writers, token, flags, label == FILE_WRITE, len, data,
			     so->sndtimeo))
			return -ENOMEM;
		*deferred = true;
		return 0;
	}
	case FILE_STAT: {
		static struct io_stat st = { .mode = S_IFSOCK | 0666, .blksize = 1460 };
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
		return so_bind(so, &req->w[0]);
	case SOCK_CONNECT:
		return so_connect(so, &req->w[0], token, deferred);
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
			put_addr(so, &so->faddr, so->fport, so->scope, &reply->w[1]);
		} else {
			put_addr(so, &so->laddr, so->lport, so->scope, &reply->w[1]);
		}
		return 0;
	case FILE_POLL:
		return server_poll(&so->watch, req, so_ready(so));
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
			.state = so->type == SOCK_STREAM ? tcp_state(so) : 0, .family = so->family,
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

static void deliver(struct socket *so, const struct ip_rcv *r, uint16_t sport,
		    const uint8_t *data, size_t len)
{
	if (so->rd_shut || so->dq_bytes + len > DGRAM_QUEUE)
		return;
	struct dgram *d = malloc(sizeof(*d) + len);
	if (!d)
		return;
	d->next = NULL;
	put_addr(so, &r->src, sport, if_index(r->ifp), &d->from);
	d->len = len;
	memcpy(d->data, data, len);
	*so->dq_tail = d;
	so->dq_tail = &d->next;
	so->dq_bytes += len;
	so_wakeup(so);
}

void udp_input(const struct ip_rcv *r, uint8_t *data, size_t len)
{
	struct udp_hdr *uh = (struct udp_hdr *)data;
	size_t ulen;
	bool v4 = addr_is4(&r->dst);

	if (len < sizeof(*uh) || (ulen = ntohs(uh->len)) < sizeof(*uh) || ulen > len)
		return;
	if (!uh->sum && !v4)
		return;                         /* (IPv6 always has one) */
	if (uh->sum && cksum_fold(cksum_add(cksum_pseudo(&r->src, &r->dst, IPPROTO_UDP, ulen),
					    data, ulen)) != 0)
		return;
	uint16_t sport = ntohs(uh->sport), dport = ntohs(uh->dport);
	uint8_t *payload = data + sizeof(*uh);
	size_t plen = ulen - sizeof(*uh);

	if (v4 && dport == 68 && r->ifp->dhcp) {
		dhcp_input(r->ifp, payload, plen);
		return;
	}
	bool delivered = false;
	for (int i = 0; i < MAX_SOCKETS; i++) {
		struct socket *so = sockets[i];
		if (!so || so->proto != IPPROTO_UDP || !so->bound || so->lport != dport ||
		    !so_family_ok(so, &r->dst))
			continue;
		bool any = addr_unspec(&so->laddr), exact = addr_eq(&so->laddr, &r->dst);
		if (!any && !exact && !r->multicast)
			continue;
		if (so->connected && (!addr_eq(&so->faddr, &r->src) || so->fport != sport))
			continue;
		/* A broadcast: to sockets bound to any address or to it, or that ask. */
		if (r->multicast && !any && !exact && !so->broadcast &&
		    !(v4 && addr_4(&so->laddr) == INADDR_BROADCAST))
			continue;
		deliver(so, r, sport, payload, plen);
		delivered = true;
		if (!r->multicast)
			break;
	}
	if (!delivered && !r->multicast)
		ip_port_unreachable(r);
}

int udp_output(const struct in6_addr *src, uint16_t sport, const struct in6_addr *dst,
	       uint16_t dport, const void *data, size_t len, struct netif *via)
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

void icmp_echo_input(const struct ip_rcv *r, const uint8_t *data, size_t len)
{
	const struct icmp_hdr *ic = (const void *)data;
	int proto = addr_is4(&r->src) ? IPPROTO_ICMP : IPPROTO_ICMPV6;
	for (int i = 0; i < MAX_SOCKETS; i++) {
		struct socket *so = sockets[i];
		if (so && so->proto == proto && so->bound && so->lport == ntohs(ic->id) &&
		    (!so->connected || addr_eq(&so->faddr, &r->src)))
			deliver(so, r, 0, data, len);
	}
}

void so_icmp_error(uint8_t proto, const struct in6_addr *dst, uint16_t sport, uint16_t dport,
		   int err, size_t mtu)
{
	for (int i = 0; i < MAX_SOCKETS; i++) {
		struct socket *so = sockets[i];
		if (!so || so->proto != proto || so->lport != sport || !addr_eq(&so->faddr, dst) ||
		    so->fport != dport)
			continue;
		if (!err) {
			if (proto == IPPROTO_TCP)
				tcp_mtu(so, mtu);       /* (datagrams: the sender keeps within it) */
		} else if (proto == IPPROTO_TCP) {
			tcp_icmp_error(so, err);
		} else if (so->connected) {
			so->error = err;        /* the next receive reports it */
			so_wakeup(so);
		}
		return;
	}
}
