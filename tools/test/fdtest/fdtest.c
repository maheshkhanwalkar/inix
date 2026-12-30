/*
 * fdtest: eventfd, timerfd and signalfd, read and polled, for make
 * test; eventfds shared with other processes (forked, spawned, passed
 * over a socket).  One line per check, "ok" or "FAIL", then "fdtest: N
 * failed".  ("fdtest -w fd n" adds n to eventfd fd: a spawned helper.)
 */
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <sys/wait.h>

static int failures;

static void check(const char *what, bool ok)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	failures += !ok;
}

static uint64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000ull + ts.tv_nsec / 1000000;
}

static void sleep_ms(int ms)
{
	struct timespec ts = { ms / 1000, ms % 1000 * 1000000L };
	nanosleep(&ts, NULL);
}

/* What fd has ready (of events), waiting up to timeout ms, by poll. */
static int polled(int fd, short events, int timeout)
{
	struct pollfd p = { .fd = fd, .events = events };
	int n = poll(&p, 1, timeout);
	return n < 0 ? -1 : n ? p.revents : 0;
}

static uint64_t get(int fd, int *err)
{
	uint64_t v = 0;
	*err = read(fd, &v, 8) == 8 ? 0 : errno;
	return v;
}

static bool put(int fd, uint64_t v)
{
	return write(fd, &v, 8) == 8;
}

/* -------------------------------------------------------------- eventfd */

static int event_fd;

/* Add 5 to the eventfd after 100 ms, from another thread. */
static void *add_later(void *arg)
{
	(void)arg;
	sleep_ms(100);
	put(event_fd, 5);
	return NULL;
}

static void eventfds(void)
{
	int err, fd = eventfd(3, EFD_NONBLOCK);
	check("eventfd: created", fd >= 0);
	check("eventfd: read takes the count", get(fd, &err) == 3 && !err);
	get(fd, &err);
	check("eventfd: empty, EAGAIN", err == EAGAIN);
	check("eventfd: empty, poll says writable only", polled(fd, POLLIN | POLLOUT, 0) == POLLOUT);
	check("eventfd: writes add up", put(fd, 2) && put(fd, 40) && get(fd, &err) == 42);
	uint64_t big = 0xfffffffffffffffeull;
	check("eventfd: the largest count", put(fd, big));
	check("eventfd: full, write EAGAIN", !put(fd, 1) && errno == EAGAIN);
	check("eventfd: full, poll says readable only", polled(fd, POLLIN | POLLOUT, 0) == POLLIN);
	check("eventfd: ~0 is EINVAL", !put(fd, ~0ull) && errno == EINVAL);
	get(fd, &err);
	close(fd);

	fd = eventfd(2, EFD_SEMAPHORE | EFD_NONBLOCK);
	check("eventfd: a semaphore takes one", get(fd, &err) == 1 && get(fd, &err) == 1);
	get(fd, &err);
	check("eventfd: ... and then none", err == EAGAIN);
	close(fd);

	/* Blocking: a read waits for another thread's write. */
	event_fd = fd = eventfd(0, 0);
	pthread_t t;
	uint64_t start = now_ms();
	pthread_create(&t, NULL, add_later, NULL);
	uint64_t v = get(fd, &err);
	check("eventfd: a blocked read gets a later write", v == 5 && now_ms() - start >= 90);
	pthread_join(t, NULL);

	/* Polled: epoll wakes when another thread writes. */
	int ep = epoll_create1(0);
	struct epoll_event e = { .events = EPOLLIN, .data.u32 = 7 };
	check("eventfd: added to epoll", epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e) == 0);
	check("eventfd: epoll, nothing yet", epoll_wait(ep, &e, 1, 0) == 0);
	start = now_ms();
	pthread_create(&t, NULL, add_later, NULL);
	int n = epoll_wait(ep, &e, 1, 2000);
	check("eventfd: epoll wakes at the write", n == 1 && e.data.u32 == 7 &&
	      (e.events & EPOLLIN) && now_ms() - start >= 90 && now_ms() - start < 1500);
	pthread_join(t, NULL);
	check("eventfd: level-triggered, still ready", epoll_wait(ep, &e, 1, 0) == 1);
	get(fd, &err);
	check("eventfd: read, not ready", epoll_wait(ep, &e, 1, 0) == 0);

	/* Edge-triggered: once per write. */
	e = (struct epoll_event){ .events = EPOLLIN | EPOLLET };
	epoll_ctl(ep, EPOLL_CTL_MOD, fd, &e);
	put(fd, 1);
	check("eventfd: edge, reported", epoll_wait(ep, &e, 1, 1000) == 1);
	check("eventfd: edge, not again", epoll_wait(ep, &e, 1, 0) == 0);
	put(fd, 1);
	check("eventfd: edge, again at the next write", epoll_wait(ep, &e, 1, 1000) == 1);
	close(ep);
	close(fd);
}

/* A child's exit status, or -1. */
static int child_status(pid_t pid)
{
	int st;
	return waitpid(pid, &st, 0) == pid && WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static bool send_fd(int sock, int fd)
{
	char byte = 0;
	union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(int))]; } u = { 0 };
	struct iovec iov = { &byte, 1 };
	struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1,
			    .msg_control = u.buf, .msg_controllen = sizeof(u.buf) };
	struct cmsghdr *c = CMSG_FIRSTHDR(&m);
	c->cmsg_level = SOL_SOCKET;
	c->cmsg_type = SCM_RIGHTS;
	c->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(c), &fd, sizeof(int));
	return sendmsg(sock, &m, 0) == 1;
}

static int recv_fd(int sock)
{
	char byte;
	union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(int))]; } u;
	struct iovec iov = { &byte, 1 };
	struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1,
			    .msg_control = u.buf, .msg_controllen = sizeof(u.buf) };
	if (recvmsg(sock, &m, 0) != 1)
		return -1;
	struct cmsghdr *c = CMSG_FIRSTHDR(&m);
	int fd = -1;
	if (c && c->cmsg_type == SCM_RIGHTS)
		memcpy(&fd, CMSG_DATA(c), sizeof(int));
	return fd;
}

/* An eventfd is one counter wherever it goes, as Linux's is. */
static void shared_eventfds(const char *self)
{
	int err, fd = eventfd(0, 0);

	/* A forked child: the same counter, both ways. */
	pid_t pid = fork();
	if (pid == 0) {
		put(fd, 7);
		_exit(get(fd, &err) == 9 ? 0 : 1);      /* (waits for the parent's) */
	}
	check("shared eventfd: a forked child's write is read here", get(fd, &err) == 7);
	put(fd, 9);
	check("shared eventfd: ours is read by the child", child_status(pid) == 0);

	/* A spawned program (exec keeps it). */
	if ((pid = fork()) == 0) {
		char arg[16];
		snprintf(arg, sizeof(arg), "%d", fd);
		execl(self, self, "-w", arg, "13", (char *)NULL);
		_exit(127);
	}
	check("shared eventfd: a program it was given adds to it",
	      get(fd, &err) == 13 && child_status(pid) == 0);
	close(fd);

	/* Passed over a local socket, made after the fork; polled here. */
	int sv[2];
	check("shared eventfd: a socket pair", socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
	if ((pid = fork()) == 0) {
		int got = recv_fd(sv[1]);
		sleep_ms(100);
		_exit(got >= 0 && put(got, 11) ? 0 : 1);
	}
	fd = eventfd(0, EFD_NONBLOCK);
	check("shared eventfd: sent", send_fd(sv[0], fd));
	int ep = epoll_create1(0);
	struct epoll_event e = { .events = EPOLLIN };
	epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e);
	check("shared eventfd: epoll wakes at the other process's write",
	      epoll_wait(ep, &e, 1, 2000) == 1 && get(fd, &err) == 11);
	check("shared eventfd: the receiver wrote", child_status(pid) == 0);
	close(ep);
	close(fd);
	close(sv[0]);
	close(sv[1]);

	/* What a write and a read cost (said, not checked). */
	fd = eventfd(0, EFD_NONBLOCK);
	uint64_t start = now_ms();
	for (int i = 0; i < 2000; i++) {
		put(fd, 1);
		get(fd, &err);
	}
	printf("info eventfd: %llu us a write and a read\n",
	       (unsigned long long)(now_ms() - start) * 1000 / 2000);
	close(fd);
}

/* -------------------------------------------------------------- timerfd */

static void timerfds(void)
{
	int err, fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
	check("timerfd: created", fd >= 0);
	get(fd, &err);
	check("timerfd: unset, EAGAIN", err == EAGAIN);

	struct itimerspec its = { .it_value = { 0, 100000000 } };
	uint64_t start = now_ms();
	check("timerfd: set for 100 ms", timerfd_settime(fd, 0, &its, NULL) == 0);
	struct itimerspec cur;
	check("timerfd: gettime says it is armed",
	      timerfd_gettime(fd, &cur) == 0 && cur.it_value.tv_nsec > 0);
	int r = polled(fd, POLLIN, 2000);
	uint64_t took = now_ms() - start;
	check("timerfd: poll wakes at expiry", r == POLLIN && took >= 90 && took < 1500);
	check("timerfd: read says once", get(fd, &err) == 1);
	get(fd, &err);
	check("timerfd: then EAGAIN", err == EAGAIN);

	/* Periodic: the expirations add up while nobody reads. */
	its = (struct itimerspec){ .it_interval = { 0, 20000000 }, .it_value = { 0, 20000000 } };
	timerfd_settime(fd, 0, &its, NULL);
	sleep_ms(210);
	uint64_t v = get(fd, &err);
	check("timerfd: periodic, expirations counted", v >= 8 && v <= 12);

	/* epoll: each expiration wakes it. */
	int ep = epoll_create1(0);
	struct epoll_event e = { .events = EPOLLIN };
	epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e);
	int woken = 0;
	for (int i = 0; i < 5; i++) {
		if (epoll_wait(ep, &e, 1, 1000) == 1 && get(fd, &err) >= 1)
			woken++;
	}
	check("timerfd: epoll wakes at each", woken == 5);

	/* Disarmed: nothing more, and settime forgets those not read. */
	its = (struct itimerspec){ 0 };
	timerfd_settime(fd, 0, &its, NULL);
	check("timerfd: disarmed, epoll times out", epoll_wait(ep, &e, 1, 100) == 0);
	close(ep);

	/* Blocking read, and an absolute time. */
	int bfd = timerfd_create(CLOCK_MONOTONIC, 0);
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	ts.tv_nsec += 100000000;
	if (ts.tv_nsec >= 1000000000) {
		ts.tv_sec++;
		ts.tv_nsec -= 1000000000;
	}
	its = (struct itimerspec){ .it_value = ts };
	start = now_ms();
	timerfd_settime(bfd, TFD_TIMER_ABSTIME, &its, NULL);
	v = get(bfd, &err);
	took = now_ms() - start;
	check("timerfd: a blocked read, at an absolute time", v == 1 && took >= 90 && took < 1500);
	check("timerfd: CANCEL_ON_SET is EINVAL",
	      timerfd_settime(bfd, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &its, NULL) < 0 &&
	      errno == EINVAL);
	close(bfd);
	close(fd);

	/* Many: more than a process's timers fails, EMFILE. */
	int fds[64], n = 0;
	while (n < 64 && (fds[n] = timerfd_create(CLOCK_MONOTONIC, 0)) >= 0)
		n++;
	check("timerfd: too many, EMFILE", n < 64 && errno == EMFILE);
	while (n > 0)
		close(fds[--n]);
	check("timerfd: closed, timers back", (fd = timerfd_create(CLOCK_REALTIME, 0)) >= 0);
	close(fd);
}

/* ------------------------------------------------------------ signalfd */

static void signalfds(void)
{
	sigset_t set;
	sigemptyset(&set);
	sigaddset(&set, SIGUSR1);
	sigaddset(&set, SIGUSR2);
	sigprocmask(SIG_BLOCK, &set, NULL);

	int fd = signalfd(-1, &set, SFD_NONBLOCK);
	check("signalfd: created", fd >= 0);
	struct signalfd_siginfo si[4];
	check("signalfd: none, EAGAIN", read(fd, si, sizeof(si)) < 0 && errno == EAGAIN);
	check("signalfd: none, poll says nothing", polled(fd, POLLIN, 0) == 0);

	kill(getpid(), SIGUSR1);
	check("signalfd: pending, poll says readable", polled(fd, POLLIN, 0) == POLLIN);
	kill(getpid(), SIGUSR2);
	ssize_t n = read(fd, si, sizeof(si));
	check("signalfd: read both", n == 2 * (ssize_t)sizeof(si[0]) &&
	      si[0].ssi_signo == SIGUSR1 && si[1].ssi_signo == SIGUSR2 &&
	      si[0].ssi_pid == (uint32_t)getpid() && si[0].ssi_code == SI_USER);
	check("signalfd: taken, none left", polled(fd, POLLIN, 0) == 0);

	/* epoll wakes when a child sends one. */
	int ep = epoll_create1(0);
	struct epoll_event e = { .events = EPOLLIN, .data.u32 = 9 };
	epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e);
	pid_t parent = getpid(), child = fork();
	if (child == 0) {
		sleep_ms(100);
		kill(parent, SIGUSR2);
		_exit(0);
	}
	uint64_t start = now_ms();
	int r = epoll_wait(ep, &e, 1, 2000);
	check("signalfd: epoll wakes at a child's signal", r == 1 && e.data.u32 == 9 &&
	      now_ms() - start >= 90);
	n = read(fd, si, sizeof(si));
	check("signalfd: ... from the child", n == sizeof(si[0]) && si[0].ssi_signo == SIGUSR2 &&
	      si[0].ssi_pid == (uint32_t)child);
	waitpid(child, NULL, 0);
	close(ep);

	/* A new mask for it: only SIGUSR1 now. */
	sigdelset(&set, SIGUSR2);
	check("signalfd: a new mask", signalfd(fd, &set, 0) == fd);
	kill(getpid(), SIGUSR2);
	check("signalfd: a signal not in it, not seen", polled(fd, POLLIN, 0) == 0);
	sigset_t pending;
	sigpending(&pending);
	check("signalfd: ... still pending", sigismember(&pending, SIGUSR2));
	struct timespec zero = { 0, 0 };
	sigset_t two;
	sigemptyset(&two);
	sigaddset(&two, SIGUSR2);
	sigtimedwait(&two, NULL, &zero);
	close(fd);
}

int main(int argc, char **argv)
{
	if (argc == 4 && strcmp(argv[1], "-w") == 0)
		return put(atoi(argv[2]), strtoull(argv[3], NULL, 10)) ? 0 : 1;
	setvbuf(stdout, NULL, _IOLBF, 0);
	eventfds();
	shared_eventfds(argv[0]);
	timerfds();
	signalfds();
	printf("fdtest: %d failed\n", failures);
	return failures != 0;
}
