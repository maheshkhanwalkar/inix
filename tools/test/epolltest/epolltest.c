/*
 * epolltest: epoll on pipes and TCP sockets, for make test.  One line
 * per check, "ok" or "FAIL", then "epolltest: N failed".
 */
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <inix/sys.h>
#include <inix/thread.h>

#define PAIRS 12

static int failures;

static void check(const char *what, bool ok)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	failures += !ok;
}

static uint64_t ms_since(uint64_t start)
{
	return (sys_clock() - start) / 1000000;
}

/* Write a byte to a descriptor after 100 ms, from another thread. */
static volatile int done;
static void later(void *arg)
{
	sys_sleep(100 * 1000000ull);
	write((int)(long)arg, "x", 1);
	done = 1;
}

static void write_later(int fd)
{
	done = 0;
	thread_create(later, (void *)(long)fd, 0);
}

static void join_later(void)
{
	while (!done)
		sys_yield();
}

/* What one file has ready, waiting up to timeout ms: an instance of its own. */
static int ready(int fd, uint32_t events, int timeout)
{
	struct epoll_event e = { .events = events, .data.fd = fd };
	int ep = epoll_create1(0), n = -1;
	if (ep >= 0 && epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e) == 0)
		n = epoll_wait(ep, &e, 1, timeout);
	close(ep);
	return n < 0 ? -1 : n ? (int)e.events : 0;
}

static void pipes(void)
{
	int p[2], q[2];
	char c;
	if (pipe(p) < 0 || pipe(q) < 0) {
		check("pipe", false);
		return;
	}
	uint64_t t = sys_clock();
	check("an empty pipe times out", ready(p[0], EPOLLIN, 100) == 0 &&
	      ms_since(t) >= 90 && ms_since(t) < 1000);
	check("a pipe's write end is writable", ready(p[1], EPOLLOUT, 0) == EPOLLOUT);
	write(p[1], "a", 1);
	check("a pipe with data is readable", ready(p[0], EPOLLIN, 0) == EPOLLIN);
	read(p[0], &c, 1);

	t = sys_clock();
	write_later(p[1]);
	check("wakes when data comes", ready(p[0], EPOLLIN, -1) == EPOLLIN && ms_since(t) >= 90);
	read(p[0], &c, 1);
	join_later();

	/* Two files, one ready: only it is reported. */
	int ep = epoll_create1(0);
	struct epoll_event e[2] = { { .events = EPOLLIN, .data.fd = p[0] },
				    { .events = EPOLLIN, .data.fd = q[0] } };
	epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &e[0]);
	epoll_ctl(ep, EPOLL_CTL_ADD, q[0], &e[1]);
	write(q[1], "b", 1);
	check("reports only what is ready",
	      epoll_wait(ep, e, 2, 1000) == 1 && e[0].data.fd == q[0]);
	close(ep);

	close(q[0]);
	check("a pipe with no reader is an error", ready(q[1], EPOLLOUT, 0) & EPOLLERR);
	close(q[1]);
	close(p[1]);
	check("a pipe with no writer is at its end", ready(p[0], EPOLLIN, 1000) & EPOLLHUP);
	close(p[0]);
	check("a descriptor not open", ready(60, EPOLLIN, 0) < 0 && errno == EBADF);
}

/* A listener on the loopback, and its port. */
static int listener(in_port_t *port)
{
	struct sockaddr_in sin = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t len = sizeof(sin);
	int l = socket(AF_INET, SOCK_STREAM, 0);
	if (l < 0 || bind(l, (struct sockaddr *)&sin, sizeof(sin)) < 0 || listen(l, PAIRS) < 0 ||
	    getsockname(l, (struct sockaddr *)&sin, &len) < 0)
		return -1;
	*port = sin.sin_port;
	return l;
}

static int dial(in_port_t port)
{
	struct sockaddr_in sin = { .sin_family = AF_INET, .sin_port = port,
				   .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	int s = socket(AF_INET, SOCK_STREAM, 0);
	if (s >= 0 && connect(s, (struct sockaddr *)&sin, sizeof(sin)) < 0) {
		close(s);
		return -1;
	}
	return s;
}

static bool has(struct epoll_event *ev, int n, uint32_t which)
{
	for (int i = 0; i < n; i++)
		if (ev[i].data.u32 == which)
			return true;
	return false;
}

static void sockets(void)
{
	in_port_t port;
	int l = listener(&port), c[PAIRS], a[PAIRS];
	char buf[16];

	if (l < 0) {
		check("listener", false);
		return;
	}
	check("a listener without connections", ready(l, EPOLLIN, 0) == 0);
	for (int i = 0; i < PAIRS; i++) {
		c[i] = dial(port);
		if (i == 0)
			check("a listener with a connection", ready(l, EPOLLIN, 1000) == EPOLLIN);
		a[i] = accept(l, NULL, NULL);
	}
	check("connections", c[PAIRS - 1] >= 0 && a[PAIRS - 1] >= 0);
	check("connected: writable, not readable",
	      ready(a[0], EPOLLIN | EPOLLOUT, 0) == EPOLLOUT);
	uint64_t t = sys_clock();
	write_later(c[0]);
	check("wakes when TCP data comes",
	      ready(a[0], EPOLLIN, 2000) == EPOLLIN && ms_since(t) >= 90);
	read(a[0], buf, sizeof(buf));
	join_later();

	/* One instance with all the accepted ends, each by its index. */
	int ep = epoll_create1(0);
	struct epoll_event ev[PAIRS], e;
	for (int i = 0; i < PAIRS; i++) {
		e = (struct epoll_event){ .events = EPOLLIN, .data.u32 = i };
		epoll_ctl(ep, EPOLL_CTL_ADD, a[i], &e);
	}
	check("adding twice", epoll_ctl(ep, EPOLL_CTL_ADD, a[0], &e) < 0 && errno == EEXIST);
	check("nothing ready", epoll_wait(ep, ev, PAIRS, 0) == 0);
	write(c[3], "3", 1);
	write(c[7], "7", 1);
	/*
	 * (inet takes them in turn: wait for the second, or a slow machine
	 * may wake us with only the first.)
	 */
	ready(a[7], EPOLLIN, 1000);
	int n = epoll_wait(ep, ev, PAIRS, 1000);
	check("reports the two ready", n == 2 && has(ev, n, 3) && has(ev, n, 7));
	n = epoll_wait(ep, ev, PAIRS, 0);
	check("level-triggered: again", n == 2 && has(ev, n, 3) && has(ev, n, 7));
	read(a[3], buf, sizeof(buf));
	n = epoll_wait(ep, ev, PAIRS, 0);
	check("once read, only the other", n == 1 && ev[0].data.u32 == 7);
	check("maxevents", epoll_wait(ep, ev, 1, 0) == 1);

	e = (struct epoll_event){ .events = EPOLLIN | EPOLLET, .data.u32 = 7 };
	epoll_ctl(ep, EPOLL_CTL_MOD, a[7], &e);
	n = epoll_wait(ep, ev, PAIRS, 0);
	check("edge-triggered: reported", n == 1 && ev[0].data.u32 == 7);
	check("edge-triggered: not again", epoll_wait(ep, ev, PAIRS, 100) == 0);
	write(c[7], "7", 1);
	n = epoll_wait(ep, ev, PAIRS, 1000);
	check("edge-triggered: new data", n == 1 && ev[0].data.u32 == 7);
	read(a[7], buf, sizeof(buf));

	e = (struct epoll_event){ .events = EPOLLIN | EPOLLONESHOT, .data.u32 = 5 };
	epoll_ctl(ep, EPOLL_CTL_MOD, a[5], &e);
	write(c[5], "5", 1);
	n = epoll_wait(ep, ev, PAIRS, 1000);
	check("one-shot: reported", n == 1 && ev[0].data.u32 == 5);
	check("one-shot: then off", epoll_wait(ep, ev, PAIRS, 100) == 0);
	epoll_ctl(ep, EPOLL_CTL_MOD, a[5], &e);
	n = epoll_wait(ep, ev, PAIRS, 0);
	check("one-shot: on again", n == 1 && ev[0].data.u32 == 5);
	epoll_ctl(ep, EPOLL_CTL_DEL, a[5], NULL);
	check("removed", epoll_wait(ep, ev, PAIRS, 100) == 0);
	check("removing twice", epoll_ctl(ep, EPOLL_CTL_DEL, a[5], NULL) < 0 && errno == ENOENT);

	t = sys_clock();
	write_later(c[11]);
	n = epoll_wait(ep, ev, PAIRS, -1);
	check("waits, and wakes when data comes",
	      n == 1 && ev[0].data.u32 == 11 && ms_since(t) >= 90);
	read(a[11], buf, sizeof(buf));
	join_later();

	close(c[9]);
	n = epoll_wait(ep, ev, PAIRS, 1000);
	check("the peer closes", n == 1 && ev[0].data.u32 == 9 && (ev[0].events & EPOLLIN));
	check("then reads the end", read(a[9], buf, sizeof(buf)) == 0);

	close(ep);
	for (int i = 0; i < PAIRS; i++) {
		if (i != 9)
			close(c[i]);
		close(a[i]);
	}
	close(l);
}

int main(void)
{
	pipes();
	sockets();
	printf("epolltest: %d failed\n", failures);
	return failures != 0;
}
