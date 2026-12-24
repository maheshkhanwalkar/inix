/*
 * nc: connect standard input and output to a TCP or UDP peer.
 *
 *   nc [-4 | -6] [-u] [-v] host port      connect
 *   nc -l [-4 | -6] [-u] [-v] port        wait for one connection (or datagram)
 *
 * It connects to the host's addresses in turn until one answers, and
 * listens on IPv6 and IPv4 both; -4 and -6 keep it to one.
 *
 * What comes in goes to standard output; standard input goes out, epoll
 * saying which has something.  At the end of standard input a TCP
 * connection is shut down for writing.  nc ends once the peer has closed
 * its side too, or as soon as it does if standard input is a terminal
 * (nobody is typing to a closed peer).
 */
#include <err.h>
#include <errno.h>
#include <netdb.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <arpa/inet.h>

static bool udp, verbose;
static int family = AF_UNSPEC;

/* Write all of buf, as long as fd takes it. */
static bool write_all(int fd, const char *buf, size_t n)
{
	while (n > 0) {
		ssize_t w = write(fd, buf, n);
		if (w <= 0)
			return false;
		buf += w;
		n -= w;
	}
	return true;
}

/*
 * Standard input to s and s to standard output, until both are done
 * (or the peer is, reading from a terminal).  Returns the exit status.
 */
static int relay(int s)
{
	static char buf[16384];
	struct epoll_event ev[2];
	bool tty = isatty(0), input = true, peer = true;
	int ep = epoll_create1(0);

	for (int i = 0; i < 2; i++) {
		int fd = i ? s : 0;
		ev[0] = (struct epoll_event){ .events = EPOLLIN, .data.fd = fd };
		if (ep < 0 || epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev[0]) < 0)
			err(1, "epoll");
	}
	for (;;) {
		int n = epoll_wait(ep, ev, 2, -1);
		if (n < 0 && errno != EINTR)
			err(1, "epoll_wait");
		for (int i = 0; i < n; i++) {
			if (ev[i].data.fd == s) {
				ssize_t r = recv(s, buf, sizeof(buf), 0);
				if (r > 0 && write_all(1, buf, r))
					continue;
				if (r < 0 && verbose)
					warn(NULL);
				if (!input || tty)
					return r < 0;
				peer = false;           /* the peer is done */
				epoll_ctl(ep, EPOLL_CTL_DEL, s, NULL);
			} else {
				ssize_t r = read(0, buf, sizeof(buf));
				if (r > 0 && write_all(s, buf, r))
					continue;
				if (udp)
					return 0;
				shutdown(s, SHUT_WR);   /* our input is done */
				if (!peer)
					return 0;
				input = false;
				epoll_ctl(ep, EPOLL_CTL_DEL, 0, NULL);
			}
		}
	}
}

static int open_socket(int af)
{
	int s = socket(af, udp ? SOCK_DGRAM : SOCK_STREAM, 0);
	if (s < 0) {
		perror("nc: socket");
		exit(1);
	}
	return s;
}

/* An address as text. */
static const char *name(const struct sockaddr *sa, socklen_t len)
{
	static char buf[NI_MAXHOST];
	if (getnameinfo(sa, len, buf, sizeof(buf), NULL, 0, NI_NUMERICHOST) != 0)
		strcpy(buf, "?");
	return buf;
}

static int dial(const char *host, const char *port)
{
	struct addrinfo hints = { .ai_family = family,
				  .ai_socktype = udp ? SOCK_DGRAM : SOCK_STREAM };
	struct addrinfo *res;
	int gai = getaddrinfo(host, port, &hints, &res);
	if (gai)
		errx(1, "%s: %s", host, gai_strerror(gai));
	int s = -1;
	for (struct addrinfo *ai = res; ai && s < 0; ai = ai->ai_next) {
		s = open_socket(ai->ai_family);
		if (connect(s, ai->ai_addr, ai->ai_addrlen) < 0) {
			warn("connect to %s port %s", name(ai->ai_addr, ai->ai_addrlen), port);
			close(s);
			s = -1;
		} else if (verbose) {
			fprintf(stderr, "Connected to %s (%s) port %s\n", host,
				name(ai->ai_addr, ai->ai_addrlen), port);
		}
	}
	freeaddrinfo(res);
	if (s < 0)
		exit(1);
	return s;
}

static int await(const char *port)
{
	int one = 1;
	struct sockaddr_storage local = { 0 };
	socklen_t locallen;
	if (family == AF_INET) {
		struct sockaddr_in *sin = (struct sockaddr_in *)&local;
		*sin = (struct sockaddr_in){ .sin_family = AF_INET, .sin_port = htons(atoi(port)) };
		locallen = sizeof(*sin);
	} else {
		struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *)&local;
		*sin6 = (struct sockaddr_in6){ .sin6_family = AF_INET6, .sin6_port = htons(atoi(port)) };
		locallen = sizeof(*sin6);
	}
	int s = open_socket(local.ss_family);
	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	int v6only = family == AF_INET6;        /* (otherwise IPv4 too) */
	if (local.ss_family == AF_INET6)
		setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, sizeof(v6only));
	if (bind(s, (struct sockaddr *)&local, locallen) < 0)
		err(1, "port %s", port);
	struct sockaddr_storage peer;
	socklen_t len = sizeof(peer);
	if (udp) {
		/* The first datagram decides who the peer is. */
		char buf[2048];
		ssize_t n = recvfrom(s, buf, sizeof(buf), MSG_PEEK, (struct sockaddr *)&peer, &len);
		if (n < 0 || connect(s, (struct sockaddr *)&peer, len) < 0) {
			perror("nc");
			exit(1);
		}
	} else {
		int c;
		if (listen(s, 1) < 0 || (c = accept(s, (struct sockaddr *)&peer, &len)) < 0) {
			perror("nc");
			exit(1);
		}
		close(s);
		s = c;
	}
	if (verbose) {
		char serv[NI_MAXSERV];
		getnameinfo((struct sockaddr *)&peer, len, NULL, 0, serv, sizeof(serv), NI_NUMERICSERV);
		fprintf(stderr, "Connection from %s port %s\n", name((struct sockaddr *)&peer, len),
			serv);
	}
	return s;
}

static int usage(void)
{
	fprintf(stderr, "usage: nc [-4 | -6] [-u] [-v] host port\n"
			"       nc -l [-4 | -6] [-u] [-v] port\n");
	return 2;
}

int main(int argc, char **argv)
{
	bool listening = false;
	int c;

	while ((c = getopt(argc, argv, "46luv")) != -1) {
		switch (c) {
		case '4': family = AF_INET; break;
		case '6': family = AF_INET6; break;
		case 'l': listening = true; break;
		case 'u': udp = true; break;
		case 'v': verbose = true; break;
		default: return usage();
		}
	}
	if (argc - optind != (listening ? 1 : 2))
		return usage();
	int s = listening ? await(argv[optind]) : dial(argv[optind], argv[optind + 1]);
	return relay(s);
}
