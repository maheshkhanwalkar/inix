/*
 * Sockets: requests to the Internet server (see INET_* and SOCK_* in
 * <inix/proto.h>).  A socket is an open file of that server, so the
 * descriptor works with read, write, close, dup and spawn like any.
 * The server's constants (AF_*, SO_*, MSG_*) are Linux's.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <netinet/in.h>
#include <inix/inet.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include "fd.h"
#include "lx.h"

int inet_server(void)
{
	static int server;
	if (!server) {
		int h = ns_lookup("inet", false);
		if (h < 0)
			return -ENETDOWN;       /* no networking */
		server = h;
	}
	return server;
}

/* A request on socket fd; a file of another server is no socket. */
static long sock_call(int fd, struct ipc_msg *m)
{
	struct ofile *of = fd_get(fd);
	long r = -ENOTSOCK;

	if (!of)
		return -EBADF;
	if (of->type == OF_FILE) {
		if (of->flags & O_NONBLOCK)
			m->w[0] |= (IPC_LABEL(m->tag) == SOCK_SEND ||
				    IPC_LABEL(m->tag) == SOCK_RECV) ? MSG_DONTWAIT : 0;
		r = ipc_rpc(of->handle, m);
		if (r == -ENOSYS || r == -ESPIPE)
			r = -ENOTSOCK;
	}
	of_put(of);
	return r;
}

/* A socket address as the protocol has it, in the words w[0..2]. */
static long pack(const struct sockaddr *sa, socklen_t len, uint64_t *w)
{
	struct inet_addr a = { 0 };

	if (!sa || len < sizeof(sa_family_t))
		return -EINVAL;
	switch (sa->sa_family) {
	case AF_UNSPEC:
		break;                  /* (connect: dissolve a datagram association) */
	case AF_INET: {
		const struct sockaddr_in *sin = (const void *)sa;
		if (len < sizeof(*sin))
			return -EINVAL;
		a.addr.s6_addr32[2] = htonl(0xffff);
		a.addr.s6_addr32[3] = sin->sin_addr.s_addr;
		a.port = sin->sin_port;
		break;
	}
	case AF_INET6: {
		const struct sockaddr_in6 *sin6 = (const void *)sa;
		if (len < sizeof(*sin6))
			return -EINVAL;
		a.addr = sin6->sin6_addr;
		a.port = sin6->sin6_port;
		a.scope = sin6->sin6_scope_id;
		break;
	}
	default:
		return -EAFNOSUPPORT;
	}
	a.family = sa->sa_family;
	memcpy(w, &a, sizeof(a));
	return 0;
}

/* An address from the server as a socket address of its family. */
static void unpack(const void *w, struct sockaddr *sa, socklen_t *len)
{
	struct inet_addr a;
	union {
		struct sockaddr_in sin;
		struct sockaddr_in6 sin6;
	} u = { 0 };
	socklen_t n;

	if (!sa || !len)
		return;
	memcpy(&a, w, sizeof(a));
	if (a.family == AF_INET6) {
		u.sin6 = (struct sockaddr_in6){ .sin6_family = AF_INET6, .sin6_port = a.port,
						.sin6_addr = a.addr, .sin6_scope_id = a.scope };
		n = sizeof(u.sin6);
	} else {
		u.sin = (struct sockaddr_in){ .sin_family = AF_INET, .sin_port = a.port,
					      .sin_addr = { a.addr.s6_addr32[3] } };
		n = sizeof(u.sin);
	}
	memcpy(sa, &u, *len < n ? *len : n);
	*len = n;
}

/* A descriptor for a socket handle the server gave us. */
static long install(int handle, int flags)
{
	struct ofile *of = of_new(OF_FILE, handle, O_RDWR | (flags & SOCK_NONBLOCK ? O_NONBLOCK : 0));
	if (!of) {
		file_close(handle);
		return -ENOMEM;
	}
	return fd_install(of, 0, flags & SOCK_CLOEXEC);
}

long lx_socket(int domain, int type, int protocol)
{
	int flags = type & (SOCK_NONBLOCK | SOCK_CLOEXEC);
	int server = inet_server();

	if (domain != AF_INET && domain != AF_INET6)
		return -EAFNOSUPPORT;
	if (server < 0)
		return server;
	struct ipc_msg m = { .tag = INET_SOCKET, .w = { type & ~flags, protocol, domain } };
	long r = ipc_rpc(server, &m);
	return r < 0 ? r : install(m.w[3], flags);
}

long lx_socketpair(int domain, int type, int protocol, int fds[2])
{
	return -EAFNOSUPPORT;   /* (no Unix domain sockets yet) */
}

long lx_bind(int fd, const struct sockaddr *addr, socklen_t len)
{
	struct ipc_msg m = { .tag = SOCK_BIND };
	long r = pack(addr, len, &m.w[0]);
	return r < 0 ? r : sock_call(fd, &m);
}

long lx_connect(int fd, const struct sockaddr *addr, socklen_t len)
{
	struct ipc_msg m = { .tag = SOCK_CONNECT };
	long r = pack(addr, len, &m.w[0]);
	return r < 0 ? r : sock_call(fd, &m);
}

long lx_listen(int fd, int backlog)
{
	struct ipc_msg m = { .tag = SOCK_LISTEN, .w = { backlog } };
	return sock_call(fd, &m);
}

long lx_accept4(int fd, struct sockaddr *addr, socklen_t *len, int flags)
{
	struct inet_addr peer;
	struct ipc_msg m = { .tag = SOCK_ACCEPT, .rbuf = &peer, .rmax = sizeof(peer) };

	if (flags & ~(SOCK_NONBLOCK | SOCK_CLOEXEC))
		return -EINVAL;
	long r = sock_call(fd, &m);
	if (r < 0)
		return r;
	if (m.rlen == sizeof(peer))
		unpack(&peer, addr, len);
	return install(m.w[3], flags);
}

long lx_accept(int fd, struct sockaddr *addr, socklen_t *len)
{
	return lx_accept4(fd, addr, len, 0);
}

long lx_sendto(int fd, const void *buf, size_t n, int flags, const struct sockaddr *to,
	       socklen_t tolen)
{
	if (n > IPC_MAX_BULK)
		n = IPC_MAX_BULK;       /* streams: a short send; datagrams: too long anyway */
	struct ipc_msg m = { .tag = SOCK_SEND, .w = { flags }, .sbuf = buf, .slen = n };
	long r = to ? pack(to, tolen, &m.w[1]) : 0;
	if (r < 0)
		return r;
	r = sock_call(fd, &m);
	if (r == -EPIPE && !(flags & MSG_NOSIGNAL))
		lx_kill(lx_getpid(), SIGPIPE);      /* (to the process, not the thread) */
	return r;
}

long lx_recvfrom(int fd, void *buf, size_t n, int flags, struct sockaddr *from,
		 socklen_t *fromlen)
{
	if (n > IPC_MAX_BULK)
		n = IPC_MAX_BULK;
	struct ipc_msg m = { .tag = SOCK_RECV, .w = { flags, n }, .rbuf = buf, .rmax = n };
	long r = sock_call(fd, &m);
	if (r < 0)
		return r;
	unpack(&m.w[1], from, fromlen);
	return m.rlen;
}

/*
 * sendmsg and recvmsg, for one buffer: the data of several is gathered
 * into (or scattered from) one of the largest size a message carries.
 * No control data is sent; none is received.
 */
long lx_sendmsg(int fd, const struct msghdr *msg, int flags)
{
	size_t n = 0;

	if (msg->msg_iovlen == 1)
		return lx_sendto(fd, msg->msg_iov[0].iov_base, msg->msg_iov[0].iov_len, flags,
				 msg->msg_name, msg->msg_namelen);
	char *buf = malloc(IPC_MAX_BULK);
	if (!buf)
		return -ENOMEM;
	for (int i = 0; i < msg->msg_iovlen && n < IPC_MAX_BULK; i++) {
		size_t k = msg->msg_iov[i].iov_len;
		if (k > IPC_MAX_BULK - n)
			k = IPC_MAX_BULK - n;
		memcpy(buf + n, msg->msg_iov[i].iov_base, k);
		n += k;
	}
	long r = lx_sendto(fd, buf, n, flags, msg->msg_name, msg->msg_namelen);
	free(buf);
	return r;
}

long lx_recvmsg(int fd, struct msghdr *msg, int flags)
{
	socklen_t namelen = msg->msg_namelen;
	long r;

	if (msg->msg_iovlen == 1) {
		r = lx_recvfrom(fd, msg->msg_iov[0].iov_base, msg->msg_iov[0].iov_len, flags,
				msg->msg_name, &namelen);
	} else {
		size_t want = 0;
		for (int i = 0; i < msg->msg_iovlen; i++)
			want += msg->msg_iov[i].iov_len;
		char *buf = malloc(IPC_MAX_BULK);
		if (!buf)
			return -ENOMEM;
		r = lx_recvfrom(fd, buf, want < IPC_MAX_BULK ? want : IPC_MAX_BULK, flags,
				msg->msg_name, &namelen);
		for (int i = 0, done = 0; r > 0 && i < msg->msg_iovlen && done < r; i++) {
			size_t k = msg->msg_iov[i].iov_len;
			if (k > (size_t)(r - done))
				k = r - done;
			memcpy(msg->msg_iov[i].iov_base, buf + done, k);
			done += k;
		}
		free(buf);
	}
	if (r >= 0) {
		msg->msg_namelen = msg->msg_name ? namelen : 0;
		msg->msg_controllen = 0;
		msg->msg_flags = 0;
	}
	return r;
}

long lx_shutdown(int fd, int how)
{
	struct ipc_msg m = { .tag = SOCK_SHUTDOWN, .w = { how } };
	return sock_call(fd, &m);
}

static long name(int fd, int peer, struct sockaddr *addr, socklen_t *len)
{
	struct ipc_msg m = { .tag = SOCK_NAME, .w = { peer } };
	long r = sock_call(fd, &m);
	if (r < 0)
		return r;
	unpack(&m.w[1], addr, len);
	return 0;
}

long lx_getsockname(int fd, struct sockaddr *addr, socklen_t *len)
{
	return name(fd, 0, addr, len);
}

long lx_getpeername(int fd, struct sockaddr *addr, socklen_t *len)
{
	return name(fd, 1, addr, len);
}

static bool is_time(int level, int opt)
{
	return level == SOL_SOCKET && (opt == SO_RCVTIMEO || opt == SO_SNDTIMEO);
}

/* Values travel as a number: an int, or a struct timeval in microseconds. */
long lx_setsockopt(int fd, int level, int opt, const void *val, socklen_t len)
{
	uint64_t v;
	if (is_time(level, opt)) {
		const struct timeval *tv = val;
		if (len < sizeof(*tv) || tv->tv_sec < 0 || tv->tv_usec < 0)
			return -EINVAL;
		v = tv->tv_sec * 1000000ull + tv->tv_usec;
	} else {
		if (len < sizeof(int))
			return -EINVAL;
		v = *(const int *)val;
	}
	struct ipc_msg m = { .tag = SOCK_SETOPT, .w = { level, opt, v } };
	return sock_call(fd, &m);
}

long lx_getsockopt(int fd, int level, int opt, void *val, socklen_t *len)
{
	struct ipc_msg m = { .tag = SOCK_GETOPT, .w = { level, opt } };
	long r = sock_call(fd, &m);
	if (r < 0)
		return r;
	if (is_time(level, opt)) {
		if (*len < sizeof(struct timeval))
			return -EINVAL;
		*(struct timeval *)val = (struct timeval){ m.w[1] / 1000000, m.w[1] % 1000000 };
		*len = sizeof(struct timeval);
	} else {
		if (*len < sizeof(int))
			return -EINVAL;
		*(int *)val = m.w[1];
		*len = sizeof(int);
	}
	return 0;
}
