/*
 * tcptest: TCP over a bad link, for make test.  One end runs in a jail
 * whose network is made bad (jail -L: lost, duplicated, reordered and
 * delayed frames), the other outside it, so that two Internet servers
 * try their TCP on each other through what a real network does:
 *
 *   tcptest -s port [-k conns]
 *       serve: echo back what each connection sends, until it ends; exit
 *       once conns of them (1 if not said) are done.
 *
 *   tcptest [-n conns] [-b bytes] [-t secs] address port
 *       open conns connections at once (1), send bytes (1 MiB) on each,
 *       ending with a FIN, and check that exactly those come back, in
 *       order, then the server's FIN.  Prints each connection's time and
 *       speed, then "tcptest: N failed".  After secs (60), says how far
 *       each got and fails.
 *
 * What is sent is a stream from a generator seeded by the connection's
 * number, so anything lost, repeated or out of order shows.
 */
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#define MAX_CONNS 16
#define BUF_SIZE  16384

/* --------------------------------------------------------------- serving */

static void *echo(void *arg)
{
	static char buf[MAX_CONNS][65536];
	static int next;
	int fd = (int)(long)arg;
	char *b = buf[__atomic_fetch_add(&next, 1, __ATOMIC_RELAXED) % MAX_CONNS];
	ssize_t n;

	while ((n = read(fd, b, sizeof(buf[0]))) > 0) {
		for (ssize_t off = 0; off < n;) {
			ssize_t w = write(fd, b + off, n - off);
			if (w < 0) {
				perror("tcptest: echo: write");
				goto out;
			}
			off += w;
		}
	}
	if (n < 0)
		perror("tcptest: echo: read");
out:
	close(fd);
	return NULL;
}

static int serve(int port, int conns)
{
	pthread_t th[MAX_CONNS];
	struct sockaddr_in sin = { .sin_family = AF_INET, .sin_port = htons(port) };
	int l = socket(AF_INET, SOCK_STREAM, 0);
	if (l < 0 || bind(l, (struct sockaddr *)&sin, sizeof(sin)) < 0 || listen(l, MAX_CONNS) < 0) {
		perror("tcptest: listen");
		return 1;
	}
	for (int i = 0; i < conns; i++) {
		int fd = accept(l, NULL, NULL);
		if (fd < 0) {
			perror("tcptest: accept");
			return 1;
		}
		if (pthread_create(&th[i], NULL, echo, (void *)(long)fd)) {
			fprintf(stderr, "tcptest: no thread\n");
			return 1;
		}
	}
	for (int i = 0; i < conns; i++)
		pthread_join(th[i], NULL);
	return 0;
}

/* ------------------------------------------------------------- connecting */

struct conn {
	int num, fd;
	size_t bytes;
	size_t sent, got;               /* so far (for a timeout's report) */
	double secs;
	const char *error;              /* NULL: all came back */
};

static struct conn conns[MAX_CONNS];
static int nconns = 1;
static size_t nbytes = 1 << 20;
static struct sockaddr_in server;

/* The stream connection num sends: a xorshift32 generator from its number. */
struct gen {
	uint32_t x;
	uint8_t b[4];
	int left;
};

static void gen_init(struct gen *g, int num)
{
	g->x = 0x9e3779b9u * (num + 1);
	g->left = 0;
}

static uint8_t gen_byte(struct gen *g)
{
	if (g->left == 0) {
		g->x ^= g->x << 13;
		g->x ^= g->x >> 17;
		g->x ^= g->x << 5;
		memcpy(g->b, &g->x, 4);
		g->left = 4;
	}
	return g->b[4 - g->left--];
}

static double now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void *writer(void *arg)
{
	struct conn *c = arg;
	static __thread uint8_t buf[BUF_SIZE];
	struct gen g;

	gen_init(&g, c->num);
	while (c->sent < c->bytes) {
		size_t n = c->bytes - c->sent < BUF_SIZE ? c->bytes - c->sent : BUF_SIZE;
		for (size_t i = 0; i < n; i++)
			buf[i] = gen_byte(&g);
		for (size_t off = 0; off < n;) {
			ssize_t w = write(c->fd, buf + off, n - off);
			if (w < 0) {
				c->error = strerror(errno);
				return NULL;
			}
			off += w;
			c->sent += w;
		}
	}
	if (shutdown(c->fd, SHUT_WR) < 0)
		c->error = strerror(errno);
	return NULL;
}

static void *run(void *arg)
{
	struct conn *c = arg;
	static __thread uint8_t buf[BUF_SIZE];
	struct gen g;
	pthread_t w;
	ssize_t n;

	double start = now();
	if ((c->fd = socket(AF_INET, SOCK_STREAM, 0)) < 0 ||
	    connect(c->fd, (struct sockaddr *)&server, sizeof(server)) < 0) {
		c->error = strerror(errno);
		return NULL;
	}
	if (pthread_create(&w, NULL, writer, c)) {
		c->error = "no thread";
		return NULL;
	}
	gen_init(&g, c->num);
	while ((n = read(c->fd, buf, sizeof(buf))) > 0) {
		for (ssize_t i = 0; i < n; i++) {
			if (c->got + i >= c->bytes) {
				c->error = "more came back than was sent";
				goto out;
			}
			if (buf[i] != gen_byte(&g)) {
				c->error = "what came back differs";
				c->got += i;
				goto out;
			}
		}
		c->got += n;
	}
	if (n < 0)
		c->error = strerror(errno);
	else if (c->got < c->bytes)
		c->error = "it ended early";
out:
	if (c->error) {
		/* (The writer may wait for ever on a server we stopped reading.) */
		pthread_detach(w);
	} else {
		pthread_join(w, NULL);
		close(c->fd);
	}
	c->secs = now() - start;
	return NULL;
}

static void timed_out(int sig)
{
	char line[128];
	for (int i = 0; i < nconns; i++) {
		int n = snprintf(line, sizeof(line), "connection %d: timed out, %zu sent, %zu back\n",
				 i, conns[i].sent, conns[i].got);
		write(1, line, n);
	}
	write(1, "tcptest: timed out\n", 19);
	_exit(1);
}

static int usage(void)
{
	fprintf(stderr, "usage: tcptest -s port [-k conns]\n"
			"       tcptest [-n conns] [-b bytes] [-t secs] address port\n");
	return 2;
}

int main(int argc, char **argv)
{
	int c, port = 0, keep = 1, secs = 60;
	while ((c = getopt(argc, argv, "s:k:n:b:t:")) != -1) {
		switch (c) {
		case 's':
			port = atoi(optarg);
			break;
		case 'k':
			keep = atoi(optarg);
			break;
		case 'n':
			nconns = atoi(optarg);
			break;
		case 'b':
			nbytes = strtoull(optarg, NULL, 0);
			break;
		case 't':
			secs = atoi(optarg);
			break;
		default:
			return usage();
		}
	}
	if (port)
		return keep < 1 || keep > MAX_CONNS ? usage() : serve(port, keep);
	if (argc - optind != 2 || nconns < 1 || nconns > MAX_CONNS || secs < 1)
		return usage();
	server = (struct sockaddr_in){ .sin_family = AF_INET, .sin_port = htons(atoi(argv[optind + 1])) };
	if (inet_pton(AF_INET, argv[optind], &server.sin_addr) != 1)
		return usage();

	signal(SIGALRM, timed_out);
	alarm(secs);
	pthread_t th[MAX_CONNS];
	for (int i = 0; i < nconns; i++) {
		conns[i] = (struct conn){ .num = i, .bytes = nbytes };
		if (pthread_create(&th[i], NULL, run, &conns[i])) {
			fprintf(stderr, "tcptest: no thread\n");
			return 1;
		}
	}
	int failed = 0;
	for (int i = 0; i < nconns; i++) {
		pthread_join(th[i], NULL);
		struct conn *k = &conns[i];
		if (k->error) {
			printf("connection %d: FAIL: %s (%zu sent, %zu back)\n", i, k->error,
			       k->sent, k->got);
			failed++;
		} else {
			printf("connection %d: ok, %.2f s, %.0f KB/s each way\n", i, k->secs,
			       k->bytes / k->secs / 1000);
		}
	}
	printf("tcptest: %d failed\n", failed);
	return failed != 0;
}
