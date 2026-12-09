/*
 * Sockets: requests to the Internet server (see INET_* and SOCK_* in
 * <inix/proto.h>).  A socket is an open file of that server, so the
 * descriptor works with read, write, close, dup and spawn like any.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <net/if.h>
#include <netinet/in.h>
#include <inix/inet.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include "../gen/fd.h"

static int inet_server(void)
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

/* Ask the server; returns w[0] of the reply. */
static long inet_call(struct ipc_msg *m)
{
	int h = inet_server();
	if (h < 0)
		return h;
	return ipc_rpc(h, m);
}

/* A request on socket fd; a file of another server is no socket. */
static long sock_call(int fd, struct ipc_msg *m)
{
	struct ofile *of = __fd_get(fd);
	if (!of)
		return -EBADF;
	if (of->type != OF_FILE)
		return -ENOTSOCK;
	long r = ipc_rpc(of->handle, m);
	return r == -ENOSYS || r == -ESPIPE ? -ENOTSOCK : r;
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
static int install(int handle)
{
	struct ofile *of = __ofile_new(OF_FILE, handle, O_RDWR);
	int fd = of ? __fd_install(of, 0) : -ENOMEM;
	if (fd < 0) {
		struct ipc_msg c = { .tag = FILE_CLOSE };
		ipc_call(handle, &c);
		sys_handle_close(handle);
		free(of);
	}
	return fd;
}

int socket(int domain, int type, int protocol)
{
	if (domain != AF_INET && domain != AF_INET6)
		return __seterr(-EAFNOSUPPORT);
	struct ipc_msg m = { .tag = INET_SOCKET, .w = { type, protocol, domain } };
	long r = inet_call(&m);
	return __seterr(r < 0 ? r : install(m.w[3]));
}

int bind(int fd, const struct sockaddr *addr, socklen_t len)
{
	struct ipc_msg m = { .tag = SOCK_BIND };
	long r = pack(addr, len, &m.w[0]);
	return __seterr(r < 0 ? r : sock_call(fd, &m));
}

int connect(int fd, const struct sockaddr *addr, socklen_t len)
{
	struct ipc_msg m = { .tag = SOCK_CONNECT };
	long r = pack(addr, len, &m.w[0]);
	return __seterr(r < 0 ? r : sock_call(fd, &m));
}

int listen(int fd, int backlog)
{
	struct ipc_msg m = { .tag = SOCK_LISTEN, .w = { backlog } };
	return __seterr(sock_call(fd, &m));
}

int accept(int fd, struct sockaddr *addr, socklen_t *len)
{
	struct inet_addr peer;
	struct ipc_msg m = { .tag = SOCK_ACCEPT, .rbuf = &peer, .rmax = sizeof(peer) };
	long r = sock_call(fd, &m);
	if (r < 0)
		return __seterr(r);
	if (m.rlen == sizeof(peer))
		unpack(&peer, addr, len);
	return __seterr(install(m.w[3]));
}

ssize_t sendto(int fd, const void *buf, size_t n, int flags, const struct sockaddr *to,
	       socklen_t tolen)
{
	if (n > IPC_MAX_BULK)
		n = IPC_MAX_BULK;               /* streams: a short send; datagrams: too long anyway */
	struct ipc_msg m = { .tag = SOCK_SEND, .w = { flags }, .sbuf = buf, .slen = n };
	long r = to ? pack(to, tolen, &m.w[1]) : 0;
	if (r < 0)
		return __seterr(r);
	r = sock_call(fd, &m);
	if (r == -EPIPE && !(flags & MSG_NOSIGNAL))
		raise(SIGPIPE);
	return __seterr(r);
}

ssize_t send(int fd, const void *buf, size_t n, int flags)
{
	return sendto(fd, buf, n, flags, NULL, 0);
}

ssize_t recvfrom(int fd, void *buf, size_t n, int flags, struct sockaddr *from,
		 socklen_t *fromlen)
{
	if (n > IPC_MAX_BULK)
		n = IPC_MAX_BULK;
	struct ipc_msg m = { .tag = SOCK_RECV, .w = { flags, n }, .rbuf = buf, .rmax = n };
	long r = sock_call(fd, &m);
	if (r < 0)
		return __seterr(r);
	unpack(&m.w[1], from, fromlen);
	return m.rlen;
}

ssize_t recv(int fd, void *buf, size_t n, int flags)
{
	return recvfrom(fd, buf, n, flags, NULL, NULL);
}

int shutdown(int fd, int how)
{
	struct ipc_msg m = { .tag = SOCK_SHUTDOWN, .w = { how } };
	return __seterr(sock_call(fd, &m));
}

static int name(int fd, int peer, struct sockaddr *addr, socklen_t *len)
{
	struct ipc_msg m = { .tag = SOCK_NAME, .w = { peer } };
	long r = sock_call(fd, &m);
	if (r < 0)
		return __seterr(r);
	unpack(&m.w[1], addr, len);
	return 0;
}

int getsockname(int fd, struct sockaddr *addr, socklen_t *len)
{
	return name(fd, 0, addr, len);
}

int getpeername(int fd, struct sockaddr *addr, socklen_t *len)
{
	return name(fd, 1, addr, len);
}

static bool is_time(int level, int opt)
{
	return level == SOL_SOCKET && (opt == SO_RCVTIMEO || opt == SO_SNDTIMEO);
}

/* Values travel as a number: an int, or a struct timeval in microseconds. */
int setsockopt(int fd, int level, int opt, const void *val, socklen_t len)
{
	uint64_t v;
	if (is_time(level, opt)) {
		const struct timeval *tv = val;
		if (len < sizeof(*tv) || tv->tv_sec < 0 || tv->tv_usec < 0)
			return __seterr(-EINVAL);
		v = tv->tv_sec * 1000000ull + tv->tv_usec;
	} else {
		if (len < sizeof(int))
			return __seterr(-EINVAL);
		v = *(const int *)val;
	}
	struct ipc_msg m = { .tag = SOCK_SETOPT, .w = { level, opt, v } };
	return __seterr(sock_call(fd, &m));
}

int getsockopt(int fd, int level, int opt, void *val, socklen_t *len)
{
	struct ipc_msg m = { .tag = SOCK_GETOPT, .w = { level, opt } };
	long r = sock_call(fd, &m);
	if (r < 0)
		return __seterr(r);
	if (is_time(level, opt)) {
		if (*len < sizeof(struct timeval))
			return __seterr(-EINVAL);
		*(struct timeval *)val = (struct timeval){ m.w[1] / 1000000, m.w[1] % 1000000 };
		*len = sizeof(struct timeval);
	} else {
		if (*len < sizeof(int))
			return __seterr(-EINVAL);
		*(int *)val = m.w[1];
		*len = sizeof(int);
	}
	return 0;
}

/* ---------------------------------------- the server's own (<inix/inet.h>) */

int inet_iflist(int i, struct inet_if *ifp)
{
	struct ipc_msg m = { .tag = INET_IFLIST, .w = { i }, .rbuf = ifp, .rmax = sizeof(*ifp) };
	long r = inet_call(&m);
	return __seterr(r < 0 ? r : m.rlen == sizeof(*ifp) ? 0 : -EIO);
}

int inet_ifset(const struct inet_if *ifp)
{
	struct ipc_msg m = { .tag = INET_IFSET, .sbuf = ifp, .slen = sizeof(*ifp) };
	return __seterr(inet_call(&m));
}

int inet_getconf(struct inet_conf *conf)
{
	struct ipc_msg m = { .tag = INET_CONF, .rbuf = conf, .rmax = sizeof(*conf) };
	long r = inet_call(&m);
	return __seterr(r < 0 ? r : m.rlen == sizeof(*conf) ? 0 : -EIO);
}

int inet_setconf(const struct inet_conf *conf)
{
	struct ipc_msg m = { .tag = INET_SETCONF, .sbuf = conf, .slen = sizeof(*conf) };
	return __seterr(inet_call(&m));
}

int inet_socklist(int *cursor, struct inet_sockinfo *si)
{
	struct ipc_msg m = { .tag = INET_SOCKLIST, .w = { *cursor }, .rbuf = si,
			     .rmax = sizeof(*si) };
	long r = inet_call(&m);
	if (r < 0)
		return __seterr(r);
	*cursor = m.w[1];
	return 0;
}

/* ---------------------------------------------- interfaces (<net/if.h>) */

unsigned if_nametoindex(const char *name)
{
	struct inet_if f;
	for (int i = 0; inet_iflist(i, &f) == 0; i++)
		if (strncmp(f.name, name, sizeof(f.name)) == 0)
			return i + 1;
	errno = ENXIO;
	return 0;
}

char *if_indextoname(unsigned index, char *name)
{
	struct inet_if f;
	if (index == 0 || inet_iflist(index - 1, &f) < 0) {
		errno = ENXIO;
		return NULL;
	}
	memcpy(name, f.name, IF_NAMESIZE);
	name[IF_NAMESIZE - 1] = '\0';
	return name;
}
