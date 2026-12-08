/*
 * nc: connect standard input and output to a TCP or UDP peer.
 *
 *   nc [-u] [-v] host port      connect
 *   nc -l [-u] [-v] port        wait for one connection (or datagram)
 *
 * What comes in goes to standard output; standard input goes out.  At
 * the end of standard input a TCP connection is shut down for writing.
 * nc ends once the peer has closed its side too, or as soon as it does
 * if standard input is a terminal (nobody is typing to a closed peer).
 */
#include <errno.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <inix/thread.h>

static bool udp, verbose;
static int input_done, peer_done, exiting;     /* (atomics: two threads) */

/* The second of the two directions to finish ends the program. */
static void finished(int *flag, int *other, int status)
{
	__atomic_store_n(flag, 1, __ATOMIC_SEQ_CST);
	if ((__atomic_load_n(other, __ATOMIC_SEQ_CST) || (flag == &peer_done && isatty(0))) &&
	    !__atomic_exchange_n(&exiting, 1, __ATOMIC_SEQ_CST))
		exit(status);
}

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

/* The socket to standard output, until the peer closes. */
static void receiver(void *arg)
{
	int s = (int)(long)arg;
	static char buf[16384];
	ssize_t n;
	while ((n = recv(s, buf, sizeof(buf), 0)) > 0)
		if (!write_all(1, buf, n))
			break;
	if (n < 0 && verbose)
		fprintf(stderr, "nc: %s\n", strerror(errno));
	finished(&peer_done, &input_done, n < 0);
}

static int open_socket(void)
{
	int s = socket(AF_INET, udp ? SOCK_DGRAM : SOCK_STREAM, 0);
	if (s < 0) {
		perror("nc: socket");
		exit(1);
	}
	return s;
}

static int dial(const char *host, const char *port)
{
	struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = udp ? SOCK_DGRAM : SOCK_STREAM };
	struct addrinfo *res;
	int err = getaddrinfo(host, port, &hints, &res);
	if (err) {
		fprintf(stderr, "nc: %s: %s\n", host, gai_strerror(err));
		exit(1);
	}
	int s = open_socket();
	if (connect(s, res->ai_addr, res->ai_addrlen) < 0) {
		fprintf(stderr, "nc: connect to %s port %s: %s\n", host, port, strerror(errno));
		exit(1);
	}
	if (verbose)
		fprintf(stderr, "Connected to %s (%s) port %s\n", host,
			inet_ntoa(((struct sockaddr_in *)res->ai_addr)->sin_addr), port);
	freeaddrinfo(res);
	return s;
}

static int await(const char *port)
{
	int one = 1;
	struct sockaddr_in sin = { .sin_family = AF_INET, .sin_port = htons(atoi(port)) };
	int s = open_socket();
	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (bind(s, (struct sockaddr *)&sin, sizeof(sin)) < 0) {
		fprintf(stderr, "nc: port %s: %s\n", port, strerror(errno));
		exit(1);
	}
	struct sockaddr_in peer;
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
	if (verbose)
		fprintf(stderr, "Connection from %s port %u\n", inet_ntoa(peer.sin_addr),
			ntohs(peer.sin_port));
	return s;
}

static int usage(void)
{
	fprintf(stderr, "usage: nc [-u] [-v] host port\n       nc -l [-u] [-v] port\n");
	return 2;
}

int main(int argc, char **argv)
{
	bool listening = false;
	int c;

	while ((c = getopt(argc, argv, "luv")) != -1) {
		switch (c) {
		case 'l': listening = true; break;
		case 'u': udp = true; break;
		case 'v': verbose = true; break;
		default: return usage();
		}
	}
	if (argc - optind != (listening ? 1 : 2))
		return usage();
	int s = listening ? await(argv[optind]) : dial(argv[optind], argv[optind + 1]);

	if (thread_create(receiver, (void *)(long)s, 0) < 0) {
		perror("nc");
		return 1;
	}
	static char buf[16384];
	ssize_t n;
	while ((n = read(0, buf, sizeof(buf))) > 0)
		if (!write_all(s, buf, n))
			break;
	if (udp)
		exit(0);
	shutdown(s, SHUT_WR);
	finished(&input_done, &peer_done, 0);
	for (;;)
		pause();                /* the receiver ends us when the peer is done */
}
