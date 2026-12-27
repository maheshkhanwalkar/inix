/*
 * Sockets: requests to the Internet server (see INET_* and SOCK_* in
 * <inix/proto.h>), or for AF_UNIX to the local server (LOCAL_*).  A
 * socket is an open file of its server, so the descriptor works with
 * read, write, close, dup and spawn like any.  The servers' constants
 * (AF_*, SO_*, MSG_*) are Linux's.
 *
 * The two take the same requests but carry addresses differently: the
 * Internet server's in three words, the local server's (a name) as bulk
 * data.  So the calls ask a socket's family first (SO_DOMAIN, kept in
 * the open file).
 *
 * Local sockets pass descriptors (SCM_RIGHTS): each goes to the server
 * as its handle, with the words that make it a descriptor again (as
 * spawn describes one), before the data; a receive that asks takes them
 * after (SOCK_PASSFD, SOCK_TAKEFD).
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <inix/inet.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/spawn.h>
#include <inix/sys.h>
#include "fd.h"
#include "lx.h"

/* The servers that make sockets, found through the name service. */
static int inet_server, local_server;

/*
 * The family of socket fd (AF_INET, AF_INET6, AF_UNIX), or -ENOTSOCK if
 * it is none.  A socket made here knows it; one inherited is asked.
 */
static int sock_family(int fd)
{
	struct ofile *of = fd_get(fd);
	long r = -ENOTSOCK;

	if (!of)
		return -EBADF;
	if (of->family) {
		r = of->family;
	} else if (of->type == OF_FILE) {
		struct ipc_msg m = { .tag = SOCK_GETOPT, .w = { SOL_SOCKET, SO_DOMAIN } };
		if (ipc_rpc(of->handle, &m) == 0)
			r = of->family = m.w[1];
	}
	of_put(of);
	return r;
}

static bool nonblocking(int fd)
{
	struct ofile *of = fd_get(fd);
	bool r = of && (of_flags(of) & O_NONBLOCK);
	if (of)
		of_put(of);
	return r;
}

/* A request on socket fd; a file of another server is no socket. */
static long sock_call(int fd, struct ipc_msg *m)
{
	struct ofile *of = fd_get(fd);
	long r = -ENOTSOCK;

	if (!of)
		return -EBADF;
	if (of->type == OF_FILE) {
		if (of_flags(of) & O_NONBLOCK)
			m->w[0] |= (IPC_LABEL(m->tag) == SOCK_SEND ||
				    IPC_LABEL(m->tag) == SOCK_RECV) ? MSG_DONTWAIT : 0;
		r = ipc_rpc(of->handle, m);
		if (r == -ENOSYS || r == -ESPIPE)
			r = -ENOTSOCK;
	}
	of_put(of);
	return r;
}

/* ------------------------------------------------ Internet addresses */

/* A socket address as the Internet server has it, in the words w[0..2]. */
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

/* Copy a socket address out, truncated to *len, which is set to its size. */
static void give(const void *addr, socklen_t n, struct sockaddr *sa, socklen_t *len)
{
	if (!sa || !len)
		return;
	memcpy(sa, addr, *len < n ? *len : n);
	*len = n;
}

/* An address from the Internet server as a socket address of its family. */
static void unpack(const void *w, struct sockaddr *sa, socklen_t *len)
{
	struct inet_addr a;
	union {
		struct sockaddr_in sin;
		struct sockaddr_in6 sin6;
	} u = { 0 };

	memcpy(&a, w, sizeof(a));
	if (a.family == AF_INET6) {
		u.sin6 = (struct sockaddr_in6){ .sin6_family = AF_INET6, .sin6_port = a.port,
						.sin6_addr = a.addr, .sin6_scope_id = a.scope };
		give(&u, sizeof(u.sin6), sa, len);
	} else {
		u.sin = (struct sockaddr_in){ .sin_family = AF_INET, .sin_port = a.port,
					      .sin_addr = { a.addr.s6_addr32[3] } };
		give(&u, sizeof(u.sin), sa, len);
	}
}

/* --------------------------------------------------- local addresses */

/*
 * The name in a struct sockaddr_un, as the local server has it, into
 * out (LOCAL_NAME_MAX bytes): a path made absolute, or an abstract name
 * (a NUL byte first) as it is.  Returns its length (0: none), or -errno.
 */
static long local_name(const struct sockaddr *sa, socklen_t len, char *out)
{
	const struct sockaddr_un *sun = (const void *)sa;
	size_t off = offsetof(struct sockaddr_un, sun_path);

	if (!sa || len < sizeof(sa_family_t))
		return -EINVAL;
	if (sa->sa_family == AF_UNSPEC)
		return 0;
	if (sa->sa_family != AF_UNIX)
		return -EAFNOSUPPORT;
	if (len <= off)
		return 0;
	size_t n = len - off < sizeof(sun->sun_path) ? len - off : sizeof(sun->sun_path);
	if (sun->sun_path[0] == '\0') {
		memcpy(out, sun->sun_path, n);
		return n;
	}
	char path[sizeof(sun->sun_path) + 1], abs[PATH_MAX];
	n = strnlen(sun->sun_path, n);
	memcpy(path, sun->sun_path, n);
	path[n] = '\0';
	long r = abspath(AT_FDCWD, path, abs);
	if (r < 0)
		return r;
	n = strlen(abs);
	if (n > LOCAL_NAME_MAX)
		return -ENAMETOOLONG;
	memcpy(out, abs, n);
	return n;
}

/* A name from the local server as a struct sockaddr_un. */
static void local_addr(const char *name, size_t n, struct sockaddr *sa, socklen_t *len)
{
	struct sockaddr_un sun = { .sun_family = AF_UNIX };
	size_t off = offsetof(struct sockaddr_un, sun_path);

	if (n > sizeof(sun.sun_path))
		n = sizeof(sun.sun_path);
	memcpy(sun.sun_path, name, n);
	/* A path is told with its NUL, as Linux does, if it fits. */
	bool nul = n && name[0] != '\0' && n < sizeof(sun.sun_path);
	give(&sun, n ? off + n + nul : sizeof(sa_family_t), sa, len);
}

/* ------------------------------------------------------------ calls */

/* A descriptor for a socket handle a server gave us. */
static long install(int handle, int flags, int family)
{
	struct ofile *of = of_new(OF_FILE, handle, O_RDWR | (flags & SOCK_NONBLOCK ? O_NONBLOCK : 0));
	if (!of) {
		file_close(handle);
		return -ENOMEM;
	}
	of->family = family;
	return fd_install(of, 0, flags & SOCK_CLOEXEC);
}

/* A new socket's handle, from inet or local; made again if the server had died. */
static long new_socket(int domain, int type, int protocol, int *handle)
{
	struct ipc_msg m = { .tag = INET_SOCKET, .w = { type, protocol, domain } };
	const char *name = "inet";
	int *server = &inet_server;
	long missing = -ENETDOWN;               /* no networking */

	if (domain == AF_UNIX) {
		if (protocol != 0)
			return -EPROTONOSUPPORT;
		name = "local";
		server = &local_server;
		missing = -EAFNOSUPPORT;
		m = (struct ipc_msg){ .tag = LOCAL_SOCKET, .w = { type } };
	} else if (domain != AF_INET && domain != AF_INET6) {
		return -EAFNOSUPPORT;
	}
	for (bool again = false;; again = true) {
		int h = ns_service(server, name, false);
		if (h < 0)
			return missing;
		struct ipc_msg req = m;
		long r = ipc_rpc(h, &req);
		if (r == 0)
			*handle = req.w[3];
		if (r != -EPIPE || again || !ns_service_lost(server, h, name))
			return r;
	}
}

long lx_socket(int domain, int type, int protocol)
{
	int flags = type & (SOCK_NONBLOCK | SOCK_CLOEXEC), h;
	long r = new_socket(domain, type & ~flags, protocol, &h);
	return r < 0 ? r : install(h, flags, domain);
}

/* Two local sockets connected to each other. */
long lx_socketpair(int domain, int type, int protocol, int fds[2])
{
	int flags = type & (SOCK_NONBLOCK | SOCK_CLOEXEC), h;

	if (domain != AF_UNIX)
		return domain == AF_INET || domain == AF_INET6 ? -EOPNOTSUPP : -EAFNOSUPPORT;
	long r = new_socket(domain, type & ~flags, protocol, &h);
	if (r < 0)
		return r;
	struct ipc_msg m = { .tag = LOCAL_PAIR };
	if ((r = ipc_rpc(h, &m)) < 0) {
		file_close(h);
		return r;
	}
	int h2 = m.w[3];
	long a = install(h, flags, AF_UNIX);
	long b = a < 0 ? (file_close(h2), a) : install(h2, flags, AF_UNIX);
	if (b < 0) {
		if (a >= 0)
			lx_close(a);
		return b;
	}
	fds[0] = a;
	fds[1] = b;
	return 0;
}

/* bind and connect: an address, the same way. */
static long address_call(int fd, uint32_t label, const struct sockaddr *addr, socklen_t len)
{
	int family = sock_family(fd);
	struct ipc_msg m = { .tag = label };
	char name[LOCAL_NAME_MAX];
	long r;

	if (family < 0)
		return family;
	if (family != AF_UNIX) {
		r = pack(addr, len, &m.w[0]);
		return r < 0 ? r : sock_call(fd, &m);
	}
	if ((r = local_name(addr, len, name)) < 0)
		return r;
	m.w[0] = nonblocking(fd) ? MSG_DONTWAIT : 0;
	m.sbuf = name;
	m.slen = r;
	return sock_call(fd, &m);
}

long lx_bind(int fd, const struct sockaddr *addr, socklen_t len)
{
	return address_call(fd, SOCK_BIND, addr, len);
}

long lx_connect(int fd, const struct sockaddr *addr, socklen_t len)
{
	return address_call(fd, SOCK_CONNECT, addr, len);
}

long lx_listen(int fd, int backlog)
{
	struct ipc_msg m = { .tag = SOCK_LISTEN, .w = { backlog } };
	return sock_call(fd, &m);
}

long lx_accept4(int fd, struct sockaddr *addr, socklen_t *len, int flags)
{
	int family = sock_family(fd);
	union {
		struct inet_addr inet;
		char name[LOCAL_NAME_MAX];
	} peer;
	struct ipc_msg m = { .tag = SOCK_ACCEPT, .rbuf = &peer, .rmax = sizeof(peer) };

	if (flags & ~(SOCK_NONBLOCK | SOCK_CLOEXEC))
		return -EINVAL;
	if (family < 0)
		return family;
	if (family == AF_UNIX && nonblocking(fd))
		m.w[0] = MSG_DONTWAIT;
	long r = sock_call(fd, &m);
	if (r < 0)
		return r;
	if (family == AF_UNIX)
		local_addr(peer.name, m.rlen, addr, len);
	else if (m.rlen == sizeof(peer.inet))
		unpack(&peer.inet, addr, len);
	return install(m.w[3], flags, family);
}

long lx_accept(int fd, struct sockaddr *addr, socklen_t *len)
{
	return lx_accept4(fd, addr, len, 0);
}

/* sendto, with nrights descriptors passed first (SOCK_PASSFD). */
static long send_to(int fd, const void *buf, size_t n, int flags, const struct sockaddr *to,
		    socklen_t tolen, int nrights)
{
	struct ipc_msg m = { .tag = SOCK_SEND, .w = { flags, 0, nrights }, .sbuf = buf };
	char *joined = NULL;
	long r = 0;

	if (to && sock_family(fd) == AF_UNIX) {
		/* The name, then the data, in one buffer. */
		char name[LOCAL_NAME_MAX];
		long k = local_name(to, tolen, name);
		if (k < 0)
			return k;
		if (n > IPC_MAX_BULK - (size_t)k)
			n = IPC_MAX_BULK - (size_t)k;
		if (!(joined = malloc(k + n)))
			return -ENOMEM;
		memcpy(joined, name, k);
		memcpy(joined + k, buf, n);
		m.w[1] = k;
		m.sbuf = joined;
		m.slen = k + n;
	} else {
		if (n > IPC_MAX_BULK)
			n = IPC_MAX_BULK;       /* streams: a short send; datagrams: too long anyway */
		m.slen = n;
		r = to ? pack(to, tolen, &m.w[1]) : 0;
	}
	if (r == 0)
		r = sock_call(fd, &m);
	free(joined);
	return r == -EPIPE && !(flags & MSG_NOSIGNAL) ? lx_epipe() : r;
}

long lx_sendto(int fd, const void *buf, size_t n, int flags, const struct sockaddr *to,
	       socklen_t tolen)
{
	return send_to(fd, buf, n, flags, to, tolen, 0);
}

/* recvfrom; with rights, *rights gets the number of descriptors that came. */
static long recv_from(int fd, void *buf, size_t n, int flags, struct sockaddr *from,
		      socklen_t *fromlen, int *rights)
{
	if (n > IPC_MAX_BULK)
		n = IPC_MAX_BULK;
	struct ipc_msg m = { .tag = SOCK_RECV, .w = { flags, n }, .rbuf = buf, .rmax = n };
	bool local = sock_family(fd) == AF_UNIX;
	char *got = NULL;

	if (local && rights)
		m.w[0] |= SOCK_RECV_RIGHTS;
	if (local && from) {
		/* The sender's name comes first. */
		if (!(got = malloc(LOCAL_NAME_MAX + n)))
			return -ENOMEM;
		m.w[0] |= SOCK_RECV_NAME;
		m.rbuf = got;
		m.rmax = LOCAL_NAME_MAX + n;
	}
	long r = sock_call(fd, &m);
	if (rights)
		*rights = r >= 0 && local ? (int)m.w[2] : 0;
	if (r >= 0 && got) {
		size_t k = m.w[1] < m.rlen ? m.w[1] : m.rlen;
		memcpy(buf, got + k, m.rlen - k);
		local_addr(got, k, from, fromlen);
	} else if (r >= 0 && local) {
		/* (nothing to tell) */
	} else if (r >= 0 && from) {
		unpack(&m.w[1], from, fromlen);
	}
	free(got);
	return r < 0 ? r : local ? r : (long)m.rlen;
}

long lx_recvfrom(int fd, void *buf, size_t n, int flags, struct sockaddr *from,
		 socklen_t *fromlen)
{
	return recv_from(fd, buf, n, flags, from, fromlen, NULL);
}

/*
 * The descriptors in msg's SCM_RIGHTS, given to the server for the next
 * send on local socket fd: how many, or -errno (none given then).
 */
static long pass_rights(int fd, const struct msghdr *msg)
{
	int n = 0;
	long r = 0;
	for (size_t off = 0; r == 0 && off + sizeof(struct cmsghdr) <= msg->msg_controllen; ) {
		struct cmsghdr *c = (struct cmsghdr *)((char *)msg->msg_control + off);
		if (c->cmsg_len < sizeof(*c) || c->cmsg_len > msg->msg_controllen - off)
			break;
		off += CMSG_ALIGN(c->cmsg_len);
		if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS)
			continue;               /* (SCM_CREDENTIALS: the server knows) */
		if (sock_family(fd) != AF_UNIX) {
			r = -EINVAL;
			break;
		}
		const int *fds = (const int *)CMSG_DATA(c);
		size_t k = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
		for (size_t i = 0; i < k && r == 0; i++) {
			struct spawn_fd d;
			if ((r = spawn_fd(fds[i], &d)) < 0)
				break;
			struct ipc_msg m = { .tag = SOCK_PASSFD | IPC_TAG_HANDLE,
					     .w = { d.klog ? OF_KLOG : d.memobj ? OF_MEMOBJ : OF_FILE,
						    d.flags, d.offset, d.handle } };
			if ((r = sock_call(fd, &m)) == 0)
				n++;
		}
	}
	if (r < 0 && n) {
		struct ipc_msg m = { .tag = SOCK_PASSFD };      /* (those given: dropped) */
		sock_call(fd, &m);
	}
	return r < 0 ? r : n;
}

/*
 * The n descriptors a receive on fd brought, as descriptors of ours, in
 * msg's control buffer as far as they fit (the rest closed: MSG_CTRUNC).
 */
static void take_rights(int fd, struct msghdr *msg, int n, int flags)
{
	struct cmsghdr *c = msg->msg_controllen >= CMSG_LEN(sizeof(int)) ? CMSG_FIRSTHDR(msg)
									   : NULL;
	size_t room = c ? (msg->msg_controllen - CMSG_LEN(0)) / sizeof(int) : 0, k = 0;
	int *fds = c ? (int *)CMSG_DATA(c) : NULL;

	for (int i = 0; i < n; i++) {
		struct ipc_msg m = { .tag = SOCK_TAKEFD };
		long type = sock_call(fd, &m);
		if (type < 0 || !(m.tag & IPC_TAG_HANDLE))
			break;
		int h = m.w[3];
		struct ofile *of = type == OF_KLOG ? of_new_klog(h, 1) : of_new(type, h, m.w[1]);
		long nfd = -ENOMEM;
		if (of) {
			of->offset = m.w[2];
			nfd = k < room ? fd_install(of, 0, flags & MSG_CMSG_CLOEXEC) : -EMSGSIZE;
			if (nfd < 0 && nfd != -ENOMEM && nfd != -EMFILE)
				of_put(of);     /* (closes h) */
		} else {
			sys_handle_close(h);
		}
		if (nfd >= 0)
			fds[k++] = nfd;
		else
			msg->msg_flags |= MSG_CTRUNC;
	}
	if (k) {
		c->cmsg_level = SOL_SOCKET;
		c->cmsg_type = SCM_RIGHTS;
		c->cmsg_len = CMSG_LEN(k * sizeof(int));
		msg->msg_controllen = CMSG_SPACE(k * sizeof(int));
	} else {
		msg->msg_controllen = 0;
	}
}

/*
 * sendmsg and recvmsg, for one buffer: the data of several is gathered
 * into (or scattered from) one of the largest size a message carries.
 * Of control data, descriptors pass (SCM_RIGHTS), on local sockets.
 */
long lx_sendmsg(int fd, const struct msghdr *msg, int flags)
{
	size_t n = 0;
	long rights = msg->msg_controllen ? pass_rights(fd, msg) : 0;

	if (rights < 0)
		return rights;
	if (msg->msg_iovlen == 1)
		return send_to(fd, msg->msg_iov[0].iov_base, msg->msg_iov[0].iov_len, flags,
			       msg->msg_name, msg->msg_namelen, rights);
	char *buf = malloc(IPC_MAX_BULK);
	if (!buf) {
		if (rights) {
			struct ipc_msg m = { .tag = SOCK_PASSFD };
			sock_call(fd, &m);
		}
		return -ENOMEM;
	}
	for (int i = 0; i < msg->msg_iovlen && n < IPC_MAX_BULK; i++) {
		size_t k = msg->msg_iov[i].iov_len;
		if (k > IPC_MAX_BULK - n)
			k = IPC_MAX_BULK - n;
		memcpy(buf + n, msg->msg_iov[i].iov_base, k);
		n += k;
	}
	long r = send_to(fd, buf, n, flags, msg->msg_name, msg->msg_namelen, rights);
	free(buf);
	return r;
}

long lx_recvmsg(int fd, struct msghdr *msg, int flags)
{
	socklen_t namelen = msg->msg_namelen;
	int rights = 0, *want_rights = msg->msg_control ? &rights : NULL;
	int rflags = flags & ~MSG_CMSG_CLOEXEC;
	long r;

	if (msg->msg_iovlen == 1) {
		r = recv_from(fd, msg->msg_iov[0].iov_base, msg->msg_iov[0].iov_len, rflags,
			      msg->msg_name, &namelen, want_rights);
	} else {
		size_t want = 0;
		for (int i = 0; i < msg->msg_iovlen; i++)
			want += msg->msg_iov[i].iov_len;
		char *buf = malloc(IPC_MAX_BULK);
		if (!buf)
			return -ENOMEM;
		r = recv_from(fd, buf, want < IPC_MAX_BULK ? want : IPC_MAX_BULK, rflags,
			      msg->msg_name, &namelen, want_rights);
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
		msg->msg_flags = 0;
		if (rights)
			take_rights(fd, msg, rights, flags);
		else
			msg->msg_controllen = 0;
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
	int family = sock_family(fd);
	char local[LOCAL_NAME_MAX];
	struct ipc_msg m = { .tag = SOCK_NAME, .w = { peer } };

	if (family < 0)
		return family;
	if (family == AF_UNIX) {
		m.rbuf = local;
		m.rmax = sizeof(local);
	}
	long r = sock_call(fd, &m);
	if (r < 0)
		return r;
	if (family == AF_UNIX)
		local_addr(local, m.rlen, addr, len);
	else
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
	} else if (level == SOL_SOCKET && opt == SO_PEERCRED) {
		if (*len < sizeof(struct ucred))
			return -EINVAL;
		*(struct ucred *)val = (struct ucred){ .pid = m.w[1], .uid = m.w[2], .gid = m.w[3] };
		*len = sizeof(struct ucred);
	} else {
		if (*len < sizeof(int))
			return -EINVAL;
		*(int *)val = m.w[1];
		*len = sizeof(int);
	}
	return 0;
}
