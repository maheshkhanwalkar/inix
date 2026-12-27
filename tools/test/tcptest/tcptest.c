/*
 * tcptest: TCP over a bad link, for make test.  One end runs in a jail
 * whose network is made bad (jail -L: lost, duplicated, reordered and
 * delayed frames), the other outside it, so that two Internet servers
 * try their TCP on each other through what a real network does:
 *
 *   tcptest -s port [-k conns]
 *       serve conns connections (1 if not said), then exit.
 *
 *   tcptest [-m echo|send|recv] [-n conns] [-b bytes] [-t secs] address port
 *       open conns connections at once (1), each moving bytes (1 MiB):
 *         echo  we send them, ending with a FIN, and the server sends
 *               back what it gets, which we check (the default);
 *         send  we send them, and the server checks them;
 *         recv  the server sends them, and we check them.
 *       Prints each connection's time and speed, then "tcptest: N
 *       failed".  After secs (60), says how far each got and fails.
 *
 * What is sent is a stream from a generator seeded by the connection's
 * number, so anything lost, repeated or out of order shows.  Each
 * connection starts with a header saying what it is for.
 */
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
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
#define MAGIC     0x54435054            /* "TCPT" */

enum { ECHO, SEND, RECV };

struct header {
	uint32_t magic, mode, num, bytes;
};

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

/* Write all of buf; false (errno set) if it cannot. */
static bool write_all(int fd, const void *buf, size_t len)
{
	for (size_t off = 0; off < len;) {
		ssize_t w = write(fd, (const char *)buf + off, len - off);
		if (w < 0)
			return false;
		off += w;
	}
	return true;
}

/* Read exactly len bytes; false at an error or the end before them. */
static bool read_all(int fd, void *buf, size_t len)
{
	for (size_t off = 0; off < len;) {
		ssize_t n = read(fd, (char *)buf + off, len - off);
		if (n <= 0)
			return false;
		off += n;
	}
	return true;
}

/*
 * Send bytes of connection num's stream on fd, counting them in *done.
 * Returns NULL, or what went wrong.
 */
static const char *send_stream(int fd, int num, size_t bytes, size_t *done)
{
	uint8_t buf[BUF_SIZE];
	struct gen g;

	gen_init(&g, num);
	while (*done < bytes) {
		size_t n = bytes - *done < BUF_SIZE ? bytes - *done : BUF_SIZE;
		for (size_t i = 0; i < n; i++)
			buf[i] = gen_byte(&g);
		if (!write_all(fd, buf, n))
			return strerror(errno);
		*done += n;
	}
	return NULL;
}

/*
 * Read connection num's stream from fd until the end, checking it and
 * that there are exactly bytes of it, counting them in *done.  Returns
 * NULL, or what went wrong.
 */
static const char *check_stream(int fd, int num, size_t bytes, size_t *done)
{
	uint8_t buf[BUF_SIZE];
	struct gen g;
	ssize_t n;

	gen_init(&g, num);
	while ((n = read(fd, buf, sizeof(buf))) > 0) {
		for (ssize_t i = 0; i < n; i++) {
			if (*done >= bytes)
				return "more came than was sent";
			if (buf[i] != gen_byte(&g))
				return "what came differs";
			++*done;
		}
	}
	if (n < 0)
		return strerror(errno);
	return *done < bytes ? "it ended early" : NULL;
}

/* --------------------------------------------------------------- serving */

static void *serve_one(void *arg)
{
	int fd = (int)(long)arg;
	struct header h;
	const char *err = NULL;
	size_t done = 0;

	if (!read_all(fd, &h, sizeof(h)) || h.magic != MAGIC) {
		err = "no header";
	} else if (h.mode == ECHO) {
		static __thread uint8_t buf[65536];
		ssize_t n;
		while (!err && (n = read(fd, buf, sizeof(buf))) > 0)
			if (!write_all(fd, buf, n))
				err = strerror(errno);
		if (n < 0)
			err = strerror(errno);
	} else if (h.mode == SEND) {
		err = check_stream(fd, h.num, h.bytes, &done);
		write_all(fd, err ? "x" : "k", 1);      /* (what we found) */
	} else if (h.mode == RECV) {
		err = send_stream(fd, h.num, h.bytes, &done);
	}
	if (err)
		fprintf(stderr, "tcptest: serving: %s\n", err);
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
		if (pthread_create(&th[i], NULL, serve_one, (void *)(long)fd)) {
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
	size_t sent, got;               /* so far (for a timeout's report) */
	double secs;
	const char *error;              /* NULL: all went well */
};

static struct conn conns[MAX_CONNS];
static int nconns = 1, mode = ECHO;
static size_t nbytes = 1 << 20;
static struct sockaddr_in server;

static double now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* (echo) Our stream out, then a FIN, beside the reader. */
static void *writer(void *arg)
{
	struct conn *c = arg;
	const char *err = send_stream(c->fd, c->num, nbytes, &c->sent);
	if (!err && shutdown(c->fd, SHUT_WR) < 0)
		err = strerror(errno);
	if (err && !c->error)
		c->error = err;
	return NULL;
}

static void *run(void *arg)
{
	struct conn *c = arg;
	struct header h = { MAGIC, mode, c->num, nbytes };
	const char *err = NULL;
	pthread_t w;
	char status;

	double start = now();
	if ((c->fd = socket(AF_INET, SOCK_STREAM, 0)) < 0 ||
	    connect(c->fd, (struct sockaddr *)&server, sizeof(server)) < 0 ||
	    !write_all(c->fd, &h, sizeof(h))) {
		c->error = strerror(errno);
		return NULL;
	}
	switch (mode) {
	case ECHO:
		if (pthread_create(&w, NULL, writer, c)) {
			c->error = "no thread";
			return NULL;
		}
		err = check_stream(c->fd, c->num, nbytes, &c->got);
		if (err) {
			/* (The writer may wait for ever on a server we stopped reading.) */
			pthread_detach(w);
			c->error = err;
			c->secs = now() - start;
			return NULL;
		}
		pthread_join(w, NULL);
		break;
	case SEND:
		err = send_stream(c->fd, c->num, nbytes, &c->sent);
		if (!err && shutdown(c->fd, SHUT_WR) < 0)
			err = strerror(errno);
		if (!err && (read(c->fd, &status, 1) != 1 || status != 'k'))
			err = "the server found it wrong";
		break;
	case RECV:
		err = check_stream(c->fd, c->num, nbytes, &c->got);
		break;
	}
	if (err && !c->error)
		c->error = err;
	close(c->fd);
	c->secs = now() - start;
	return NULL;
}

static void timed_out(int sig)
{
	char line[128];
	for (int i = 0; i < nconns; i++) {
		int n = snprintf(line, sizeof(line), "connection %d: timed out, %zu sent, %zu got\n",
				 i, conns[i].sent, conns[i].got);
		write(1, line, n);
	}
	write(1, "tcptest: timed out\n", 19);
	_exit(1);
}

static int usage(void)
{
	fprintf(stderr, "usage: tcptest -s port [-k conns]\n"
			"       tcptest [-m echo|send|recv] [-n conns] [-b bytes] [-t secs] "
			"address port\n");
	return 2;
}

int main(int argc, char **argv)
{
	int c, port = 0, keep = 1, secs = 60;
	while ((c = getopt(argc, argv, "s:k:m:n:b:t:")) != -1) {
		switch (c) {
		case 's':
			port = atoi(optarg);
			break;
		case 'k':
			keep = atoi(optarg);
			break;
		case 'm':
			if (strcmp(optarg, "echo") == 0)
				mode = ECHO;
			else if (strcmp(optarg, "send") == 0)
				mode = SEND;
			else if (strcmp(optarg, "recv") == 0)
				mode = RECV;
			else
				return usage();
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
	if (argc - optind != 2 || nconns < 1 || nconns > MAX_CONNS || secs < 1 ||
	    nbytes > UINT32_MAX)
		return usage();
	server = (struct sockaddr_in){ .sin_family = AF_INET,
				       .sin_port = htons(atoi(argv[optind + 1])) };
	if (inet_pton(AF_INET, argv[optind], &server.sin_addr) != 1)
		return usage();

	signal(SIGALRM, timed_out);
	alarm(secs);
	pthread_t th[MAX_CONNS];
	for (int i = 0; i < nconns; i++) {
		conns[i] = (struct conn){ .num = i };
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
			printf("connection %d: FAIL: %s (%zu sent, %zu got)\n", i, k->error,
			       k->sent, k->got);
			failed++;
		} else {
			printf("connection %d: ok, %.2f s, %.0f KB/s\n", i, k->secs,
			       nbytes / k->secs / 1000);
		}
	}
	printf("tcptest: %d failed\n", failed);
	return failed != 0;
}
