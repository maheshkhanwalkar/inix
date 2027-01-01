/*
 * Waiting for files: epoll, and poll and select on the same means.
 *
 * Whether a file is ready only its server knows, so we ask it
 * (FILE_POLL, see <inix/proto.h>), and ask it to watch the file and
 * notify our endpoint, once, when it becomes ready.  The bits it sends
 * name the descriptor (bit fd % 64), so after a wakeup only the files
 * whose bit fired are asked again.  A notification is only ever a hint:
 * the file is asked before anything is reported, so a stale one costs a
 * question and nothing else.
 *
 * A watch is named by its watcher id: our pid, the instance and the
 * descriptor.  A server keeps one watch per id, so asking again
 * replaces a watch rather than adding one.
 *
 * epoll keeps its watches at the servers between waits: a wait asks only
 * the files that fired, were added or changed, or (level-triggered)
 * were reported last time.  A file added or changed while another
 * thread waits on the set is asked at once (and watched), and the
 * waiter woken if it is ready: as on Linux, where one thread adds what
 * another's wait then reports (PipeWire's loops, GLib's).  poll and select ask all their files each
 * call, then wait, with one endpoint for each thread.
 *
 * A set's members are descriptors, each with the file it was when added
 * (its serial): a descriptor closed is no longer a member, even when
 * its number is used again, as Linux drops a file closed from its sets.
 *
 * An epoll set is a file too, which may be polled or be in another set
 * (as Wayland's event loops and libinput's are): readable when one of
 * its members is ready.  Asked, it asks its members on the asker's
 * behalf, with the asker's endpoint and bits, so that if none is ready
 * the one that becomes so notifies the asker itself; and its own next
 * wait asks them all again, which takes their watches back.
 *
 * A forked child cannot hear on its parent's endpoints, and must not
 * replace its parent's watches: it has endpoints of its own, and its
 * pid in its watcher ids, and each epoll set asks all its files again
 * (epoll_atfork).  The sets are then the child's, not shared as Linux
 * shares them.
 */
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/sys.h>
#include "fd.h"
#include "atomic.h"
#include "lock.h"
#include "lx.h"

#define WORDS       (FD_MAX / 64)
#define NEST_MAX    4               /* sets in sets in sets..., as Linux's */
#define BIT(fd)     (1ull << ((fd) % 64))
#define WANT        (EPOLLIN | EPOLLOUT)        /* what servers know of */

static unsigned next_owner;     /* (instances and polling threads, for watcher ids) */

static unsigned new_owner(void)
{
	return a_fetch_add((volatile int *)&next_owner, 1) & 0xfffff;
}

static uint64_t pid;            /* ours, once asked (0 again in a forked child) */

static uint64_t watcher(unsigned owner, int fd)
{
	if (!pid)
		pid = sys_getpid();
	return pid << 32 | (uint64_t)owner << 12 | fd;
}

/* What servers are asked for, from EPOLL* (and POLL*) events, and back. */
static unsigned to_server(unsigned events)
{
	return (events & (EPOLLIN | EPOLLRDNORM) ? EPOLLIN : 0) |
	       (events & (EPOLLOUT | EPOLLWRNORM) ? EPOLLOUT : 0);
}

static unsigned from_server(unsigned ready, unsigned events)
{
	unsigned r = ready & (EPOLLERR | EPOLLHUP);
	if (ready & EPOLLIN)
		r |= events & (EPOLLIN | EPOLLRDNORM);
	if (ready & EPOLLOUT)
		r |= events & (EPOLLOUT | EPOLLWRNORM);
	return r;
}

static unsigned epoll_peek(struct epoll *e, unsigned events, uint64_t bits, int ep);

/*
 * Which of 'events' (EPOLLIN, EPOLLOUT) the open file has ready.  With
 * bits, and none is (or with POLL_EDGE, regardless), the server watches
 * for them and notifies ep; without, it forgets the watch.  A file of a
 * server that never makes anyone wait is always ready.
 */
static unsigned ask(struct ofile *of, unsigned events, uint64_t bits, uint64_t id, int ep)
{
	if (of->type == OF_PROC) {             /* readable once it has exited */
		if (sys_wait(of->handle, WNOHANG) >= 0)
			return events & EPOLLIN;
		if (bits)
			sys_proc_watch(of->handle, ep, bits);   /* (at once, if it has since) */
		return 0;
	}
	if (of->type == OF_TIMER || of->type == OF_SIGNAL)
		return fdobj_poll(of, events, bits, ep);
	if (of->type == OF_EPOLL)
		return epoll_peek(of->epoll, events, bits, ep);
	if (of->type == OF_INOTIFY)
		return notify_poll(of, events, bits, id, ep);
	if (of->type != OF_FILE)
		return events & WANT;           /* the kernel log, a memfd */
	struct ipc_msg m = { .tag = FILE_POLL, .w = { events, bits, id, ep } };
	if (bits)
		m.tag |= IPC_TAG_HANDLE;
	long r = ipc_rpc(of->handle, &m);
	if (r == -ENOSYS || r == -ESPIPE || r == -ENOTTY)
		return events & WANT;           /* (it does not know FILE_POLL) */
	return r < 0 ? EPOLLERR : (unsigned)r;
}

/*
 * Wait for notifications until the deadline (sys_clock(); 0: none).
 * Returns the bits, 0 when the time is up, or -errno (a signal: EINTR).
 */
static long await(int ep, uint64_t deadline)
{
	struct ipc_msg m = { 0 };
	for (;;) {
		long r = deadline ? ipc_recv_until(ep, deadline, &m) : ipc_recv(ep, &m);
		if (r == -ETIMEDOUT)
			return 0;
		if (r < 0)
			return r;
		if (IPC_LABEL(m.tag) == IPC_LABEL_NOTIFY && m.w[0])
			return m.w[0];
	}
}

/* The bits of the notifications ep has already, without waiting. */
static uint64_t pending(int ep)
{
	struct ipc_msg m = { 0 };
	uint64_t bits = 0;
	while (ipc_recv_until(ep, 1, &m) >= 0)
		if (IPC_LABEL(m.tag) == IPC_LABEL_NOTIFY)
			bits |= m.w[0];
	return bits;
}

/* A deadline for sys_clock() from a timeout in ms (< 0, or no ts: none, 0). */
static uint64_t deadline_ms(int ms)
{
	return ms < 0 ? 0 : sys_clock() + (uint64_t)ms * 1000000;
}

static uint64_t deadline_ts(const struct timespec *ts)
{
	if (!ts)
		return 0;
	return sys_clock() + ts->tv_sec * 1000000000ull + ts->tv_nsec;
}

/* Wait with the signal mask 'mask' (if any) instead of ours meanwhile. */
static long await_masked(int ep, uint64_t deadline, const sigset_t *mask)
{
	sigset_t old;
	if (mask)
		sys_sigprocmask(SIG_SETMASK, mask, &old, _NSIG / 8);
	long r = await(ep, deadline);
	if (mask)
		sys_sigprocmask(SIG_SETMASK, &old, NULL, _NSIG / 8);
	return r;
}

/* ----------------------------------------------------------------- epoll */

struct epoll {
	int ep;                         /* where the servers notify us */
	unsigned owner;                 /* for the watcher ids */
	volatile int lock[1];
	uint64_t members[WORDS];        /* descriptors in the set */
	uint64_t recheck[WORDS];        /* to ask at the next wait */
	uint64_t off[WORDS];            /* EPOLLONESHOT ones reported: until EPOLL_CTL_MOD */
	int waiting;                    /* threads in a wait, not holding the lock */
	struct epoll_event ev[FD_MAX];  /* by descriptor */
	uint64_t file[FD_MAX];          /* ... and the file it was added as (its serial) */
};

#define HAS(set, fd)    ((set)[(fd) / 64] >> ((fd) % 64) & 1)
#define ADD(set, fd)    ((set)[(fd) / 64] |= 1ull << ((fd) % 64))
#define DEL(set, fd)    ((set)[(fd) / 64] &= ~(1ull << ((fd) % 64)))

/* Member fd's file, held (of_put), or NULL: closed since it was added. */
static struct ofile *member(struct epoll *e, int fd)
{
	struct ofile *of = fd_get(fd);
	if (of && of->serial != e->file[fd]) {
		of_put(of);
		of = NULL;
	}
	return of;
}

void epoll_free(struct epoll *e)
{
	sys_handle_close(e->ep);
	free(e);
}

long lx_epoll_create1(int flags)
{
	if (flags & ~EPOLL_CLOEXEC)
		return -EINVAL;
	struct epoll *e = calloc(1, sizeof(*e));
	if (!e)
		return -ENOMEM;
	if ((e->ep = sys_endpoint_create()) < 0) {
		long err = e->ep;
		free(e);
		return err;
	}
	e->owner = new_owner();
	struct ofile *of = of_new(OF_EPOLL, e->ep, O_RDONLY);
	if (!of) {
		epoll_free(e);
		return -ENOMEM;
	}
	of->epoll = e;
	return fd_install(of, 0, flags & EPOLL_CLOEXEC);
}

long lx_epoll_create(int size)
{
	return size <= 0 ? -EINVAL : lx_epoll_create1(0);
}

/* The instance of epfd, with a reference to its file in *ofp. */
static struct epoll *get_epoll(int epfd, struct ofile **ofp)
{
	struct ofile *of = fd_get(epfd);
	if (of && of->type == OF_EPOLL) {
		*ofp = of;
		return of->epoll;
	}
	of_put(of);
	return NULL;
}

/*
 * Does set 'from' have 'to' in it, or in a set in it...?  (Or are they
 * nested too deep to tell: as good as a loop.)  No set is locked while
 * those in it are looked at.
 */
static bool reaches(struct epoll *from, struct epoll *to, int depth)
{
	uint64_t members[WORDS];
	bool found = depth > NEST_MAX;
	LOCK(from->lock);
	memcpy(members, from->members, sizeof(members));
	UNLOCK(from->lock);
	for (int w = 0; w < WORDS && !found; w++) {
		for (uint64_t m = members[w]; m && !found; m &= m - 1) {
			struct ofile *of = member(from, w * 64 + __builtin_ctzll(m));
			if (of && of->type == OF_EPOLL)
				found = of->epoll == to || reaches(of->epoll, to, depth + 1);
			of_put(of);
		}
	}
	return found;
}

/*
 * The set as a file (ask): readable if a member is ready.  The members
 * are asked with the asker's bits and endpoint, so that if none is
 * ready the first to become so notifies the asker; and are all asked
 * again at the set's own next wait, for their watches to be its again.
 * (A set is never writable.)
 */
static unsigned epoll_peek(struct epoll *e, unsigned events, uint64_t bits, int ep)
{
	unsigned ready = 0;
	if (!(events & EPOLLIN))
		return 0;
	LOCK(e->lock);
	for (int w = 0; w < WORDS && !ready; w++) {
		for (uint64_t m = e->members[w] & ~e->off[w]; m && !ready; m &= m - 1) {
			int fd = w * 64 + __builtin_ctzll(m);
			struct ofile *of = member(e, fd);
			if (!of)
				continue;
			uint32_t want = e->ev[fd].events;
			ready = from_server(ask(of, to_server(want), bits, watcher(e->owner, fd), ep),
					    want);
			of_put(of);
		}
	}
	for (int w = 0; w < WORDS; w++)
		e->recheck[w] |= e->members[w];
	UNLOCK(e->lock);
	return ready ? EPOLLIN : 0;
}

long lx_epoll_ctl(int epfd, int op, int fd, struct epoll_event *event)
{
	struct ofile *eof, *of = fd_get(fd);
	struct epoll *e = get_epoll(epfd, &eof);
	long r = 0;

	if (!e || !of) {
		r = -EBADF;
		goto out;
	}
	if (of->type == OF_EPOLL && (of->epoll == e || reaches(of->epoll, e, 1))) {
		r = of->epoll == e ? -EINVAL : -ELOOP;
		goto out;
	}
	LOCK(e->lock);
	bool in = HAS(e->members, fd) && e->file[fd] == of->serial;
	switch (op) {
	case EPOLL_CTL_ADD:
	case EPOLL_CTL_MOD:
		if (in != (op == EPOLL_CTL_MOD)) {
			r = in ? -EEXIST : -ENOENT;
			break;
		}
		e->ev[fd] = *event;
		e->file[fd] = of->serial;
		ADD(e->members, fd);
		ADD(e->recheck, fd);    /* asked, and watched, at the next wait */
		DEL(e->off, fd);
		if (e->waiting) {
			/* ... and now, for the wait already begun: woken if it is ready. */
			uint32_t want = event->events;
			unsigned edge = want & EPOLLET ? POLL_EDGE : 0;
			if (from_server(ask(of, to_server(want) | edge, BIT(fd), watcher(e->owner, fd),
					    e->ep), want))
				ipc_notify(e->ep, BIT(fd));
		}
		break;
	case EPOLL_CTL_DEL:
		if (!in) {
			r = -ENOENT;
			break;
		}
		DEL(e->members, fd);
		DEL(e->recheck, fd);
		ask(of, 0, 0, watcher(e->owner, fd), 0);        /* the server forgets it */
		break;
	default:
		r = -EINVAL;
	}
	UNLOCK(e->lock);
out:
	of_put(of);
	if (e)
		of_put(eof);
	return r;
}

/*
 * Ask the members in todo (all words, or those whose bit is in 'bits'),
 * and report those ready, up to max.  Called with the instance locked.
 */
static int epoll_scan(struct epoll *e, uint64_t *todo, struct epoll_event *events, int max)
{
	int n = 0;
	for (int w = 0; w < WORDS; w++) {
		for (uint64_t m = todo[w] & e->members[w] & ~e->off[w]; m; m &= m - 1) {
			int fd = w * 64 + __builtin_ctzll(m);
			if (n == max) {
				e->recheck[w] |= m;     /* the rest, next time */
				break;
			}
			struct ofile *of = member(e, fd);
			if (!of) {
				DEL(e->members, fd);    /* closed */
				continue;
			}
			uint32_t want = e->ev[fd].events;
			unsigned edge = want & EPOLLET ? POLL_EDGE : 0;
			unsigned ready = from_server(ask(of, to_server(want) | edge, BIT(fd),
							 watcher(e->owner, fd), e->ep), want);
			of_put(of);
			if (!ready)
				continue;               /* (watched now) */
			events[n].events = ready;
			events[n++].data = e->ev[fd].data;
			if (want & EPOLLONESHOT)
				ADD(e->off, fd);
			else if (!edge)
				ADD(e->recheck, fd);    /* level: still ready next time? */
		}
	}
	return n;
}

long lx_epoll_pwait(int epfd, struct epoll_event *events, int max, int timeout,
		    const sigset_t *mask, size_t masksize)
{
	struct ofile *eof;
	struct epoll *e = get_epoll(epfd, &eof);
	uint64_t todo[WORDS];
	long n;

	if (!e)
		return -EBADF;
	if (max <= 0) {
		of_put(eof);
		return -EINVAL;
	}
	uint64_t deadline = deadline_ms(timeout);
	LOCK(e->lock);
	memcpy(todo, e->recheck, sizeof(todo));
	memset(e->recheck, 0, sizeof(todo));
	/*
	 * What fired since the last wait is asked now, with the rest: left
	 * queued, it would be asked again after this wait's answers, and an
	 * edge-triggered file reported twice for one change; and a wait that
	 * does not wait would never take it.
	 */
	uint64_t fired = pending(e->ep);
	for (int w = 0; fired && w < WORDS; w++)
		todo[w] |= fired;
	for (;;) {
		n = epoll_scan(e, todo, events, max);
		if (n || timeout == 0)
			break;
		e->waiting++;
		UNLOCK(e->lock);
		long bits = await_masked(e->ep, deadline, mask);
		LOCK(e->lock);
		e->waiting--;
		if (bits <= 0) {
			n = bits;
			break;
		}
		for (int w = 0; w < WORDS; w++)
			todo[w] = bits | e->recheck[w];
		memset(e->recheck, 0, sizeof(todo));
	}
	UNLOCK(e->lock);
	of_put(eof);
	return n;
}

long lx_epoll_wait(int epfd, struct epoll_event *events, int max, int timeout)
{
	return lx_epoll_pwait(epfd, events, max, timeout, NULL, 0);
}

/* ------------------------------------------------------ poll, select */

/* The thread's endpoint for poll, closed when it exits. */
static pthread_key_t poll_key;
static pthread_once_t poll_once = PTHREAD_ONCE_INIT;

struct poller {
	int ep;
	unsigned owner;
};

static void poller_free(void *p)
{
	sys_handle_close(((struct poller *)p)->ep);
	free(p);
}

static bool poll_keyed;

static void poll_init(void)
{
	poll_keyed = pthread_key_create(&poll_key, poller_free) == 0;
}

/*
 * fork's child (fork.c): fresh endpoints, for the forking thread's poll
 * and for each epoll set of=*, whose members are all asked again at the
 * next wait.  (The copies of the parent's endpoints are closed.)
 */
void epoll_atfork(struct ofile *of)
{
	if (!of) {
		pid = 0;
		struct poller *p = poll_keyed ? pthread_getspecific(poll_key) : NULL;
		if (p) {
			sys_handle_close(p->ep);
			p->ep = sys_endpoint_create();
			if (p->ep < 0) {
				pthread_setspecific(poll_key, NULL);
				free(p);
			}
		}
		return;
	}
	struct epoll *e = of->epoll;
	e->lock[0] = 0;
	sys_handle_close(e->ep);
	of->handle = e->ep = sys_endpoint_create();     /* (failing: waits fail) */
	memcpy(e->recheck, e->members, sizeof(e->recheck));
}

static struct poller *poller(void)
{
	pthread_once(&poll_once, poll_init);
	struct poller *p = pthread_getspecific(poll_key);
	if (!p && (p = malloc(sizeof(*p)))) {
		if ((p->ep = sys_endpoint_create()) < 0) {
			free(p);
			return NULL;
		}
		p->owner = new_owner();
		pthread_setspecific(poll_key, p);
	}
	return p;
}

int poll_endpoint(void)
{
	struct poller *p = poller();
	return p ? p->ep : -ENOMEM;
}

/*
 * Wait until of is readable, as poll would (a read that would wait:
 * an inotify instance's).  Its watcher id is the thread's, with a
 * descriptor number no descriptor has.
 */
long wait_readable(struct ofile *of)
{
	struct poller *p = poller();
	if (!p)
		return -ENOMEM;
	while (!ask(of, EPOLLIN, 1, watcher(p->owner, FD_MAX), p->ep)) {
		long r = await(p->ep, 0);
		if (r < 0)
			return r;
	}
	return 0;
}

/* Is a descriptor in fds more than once? */
static bool has_dups(const struct pollfd *fds, nfds_t n)
{
	uint64_t seen[WORDS] = { 0 };
	for (nfds_t i = 0; i < n; i++) {
		int fd = fds[i].fd;
		if (fd < 0 || fd >= FD_MAX)
			continue;
		if (HAS(seen, fd))
			return true;
		ADD(seen, fd);
	}
	return false;
}

/* The events of all of fd's entries. */
static unsigned all_events(const struct pollfd *fds, nfds_t n, int fd)
{
	unsigned events = 0;
	for (nfds_t i = 0; i < n; i++)
		if (fds[i].fd == fd)
			events |= fds[i].events;
	return events;
}

/*
 * A descriptor may be in fds more than once (ssh polls its connection
 * for reading and for writing in two entries).  Its server is asked for
 * all of their events each time: the watch is one, under one watcher
 * id, and an ask for fewer would take the others' away.  Each entry
 * gets its own events of the answer.
 */
long lx_ppoll(struct pollfd *fds, nfds_t n, const struct timespec *ts, const sigset_t *mask,
	      size_t masksize)
{
	struct poller *p = poller();
	uint64_t deadline = deadline_ts(ts), bits = ~0ull;

	if (!p)
		return -ENOMEM;
	if (n > FD_MAX)
		return -EINVAL;
	bool dups = has_dups(fds, n);
	for (;;) {
		long count = 0;
		for (nfds_t i = 0; i < n; i++) {
			int fd = fds[i].fd;
			if (fd < 0) {
				fds[i].revents = 0;
				continue;
			}
			if (!(bits & BIT(fd))) {
				count += fds[i].revents != 0;
				continue;       /* (not woken for: as it was) */
			}
			struct ofile *of = fd_get(fd);
			if (!of) {
				fds[i].revents = POLLNVAL;
				count++;
				continue;
			}
			unsigned want = fds[i].events;
			unsigned all = dups ? all_events(fds, n, fd) : want;
			fds[i].revents = from_server(ask(of, to_server(all), BIT(fd),
							 watcher(p->owner, fd), p->ep),
						     want | EPOLLERR | EPOLLHUP);
			of_put(of);
			count += fds[i].revents != 0;
		}
		if (count || (ts && !ts->tv_sec && !ts->tv_nsec))
			return count;
		long r = await_masked(p->ep, deadline, mask);
		if (r <= 0)
			return r;
		bits = r;
	}
}

long lx_poll(struct pollfd *fds, nfds_t n, int timeout)
{
	struct timespec ts = { timeout / 1000, timeout % 1000 * 1000000 };
	return lx_ppoll(fds, n, timeout < 0 ? NULL : &ts, NULL, 0);
}

/* select, as poll: a set becomes a pollfd for each descriptor in it. */
long lx_pselect6(int n, fd_set *rd, fd_set *wr, fd_set *ex, const struct timespec *ts,
		 const void *data)
{
	struct pollfd pfd[FD_SETSIZE];
	const sigset_t *mask = data ? *(const sigset_t *const *)data : NULL;
	int count = 0;

	if (n < 0 || n > FD_SETSIZE)
		return -EINVAL;
	for (int fd = 0; fd < n; fd++) {
		short ev = (rd && FD_ISSET(fd, rd) ? POLLIN : 0) |
			   (wr && FD_ISSET(fd, wr) ? POLLOUT : 0) |
			   (ex && FD_ISSET(fd, ex) ? POLLPRI : 0);
		if (ev)
			pfd[count++] = (struct pollfd){ .fd = fd, .events = ev };
	}
	long r = lx_ppoll(pfd, count, ts, mask, _NSIG / 8);
	if (r < 0)
		return r;
	for (int i = 0; i < count; i++)
		if (pfd[i].revents & POLLNVAL)
			return -EBADF;
	if (rd)
		FD_ZERO(rd);
	if (wr)
		FD_ZERO(wr);
	if (ex)
		FD_ZERO(ex);
	r = 0;
	for (int i = 0; i < count; i++) {
		short got = pfd[i].revents;
		if (rd && (got & (POLLIN | POLLHUP | POLLERR)) && (pfd[i].events & POLLIN))
			FD_SET(pfd[i].fd, rd), r++;
		if (wr && (got & (POLLOUT | POLLERR)) && (pfd[i].events & POLLOUT))
			FD_SET(pfd[i].fd, wr), r++;
	}
	return r;
}

long lx_select(int n, fd_set *rd, fd_set *wr, fd_set *ex, struct timeval *tv)
{
	struct timespec ts;
	if (tv)
		ts = (struct timespec){ tv->tv_sec, tv->tv_usec * 1000 };
	return lx_pselect6(n, rd, wr, ex, tv ? &ts : NULL, NULL);
}
