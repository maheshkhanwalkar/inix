/*
 * epoll (see <sys/epoll.h>).
 *
 * Whether a file is ready only its server knows, so we ask it
 * (FILE_POLL, see <inix/proto.h>), and ask it to watch the file and
 * notify the instance's endpoint, once, when it becomes ready.  The bit
 * it sends is the descriptor's (there are FD_MAX = 64 descriptors, one
 * per bit), so after a wakeup only the files that fired are asked again.
 * A notification is only ever a hint: the file is asked before anything
 * is reported, so a stale one costs a question and nothing else.
 *
 * Watches stay at the servers between waits: a wait asks only the files
 * that fired, were added or changed, or (level-triggered) were reported
 * last time.  With many files and few of them busy, a wait costs as
 * much as the busy ones.
 *
 * A watch is named by its watcher id: our pid, the instance and the
 * descriptor.  A server keeps one watch per id, so asking again replaces
 * a watch rather than adding one.
 *
 * (poll and select could be built on this: an instance kept by poll,
 * changed to match each call's set, gives them the same economy.)
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/wait.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/sys.h>
#include "../gen/fd.h"

#define BIT(fd)     (1ull << (fd))
#define WANT        (EPOLLIN | EPOLLOUT)        /* what servers know of */

static uint64_t watcher(unsigned owner, int fd)
{
	static uint64_t pid;
	if (!pid)
		pid = sys_getpid();
	return pid << 32 | (uint64_t)owner << 8 | fd;
}

/* What servers are asked for, from EPOLL* events, and back. */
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
	if (of->type != OF_FILE)
		return events & WANT;           /* the kernel log */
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
 * Returns the bits, 0 when the time is up, or -errno.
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

static uint64_t deadline_ms(int ms)
{
	return ms < 0 ? 0 : sys_clock() + (uint64_t)ms * 1000000;
}

/* ----------------------------------------------------------------- epoll */

static unsigned next_owner;     /* (instances, for watcher ids) */

struct epoll {
	int ep;                         /* where the servers notify us */
	unsigned owner;                 /* for the watcher ids */
	uint64_t members;               /* descriptors in the set */
	uint64_t recheck;               /* to ask at the next wait */
	uint64_t off;                   /* EPOLLONESHOT ones reported: until EPOLL_CTL_MOD */
	struct epoll_event ev[FD_MAX];  /* by descriptor */
};

void __epoll_free(struct epoll *e)
{
	sys_handle_close(e->ep);
	free(e);
}

int epoll_create1(int flags)
{
	(void)flags;                    /* (nothing is inherited anyway) */
	struct epoll *e = calloc(1, sizeof(*e));
	if (!e)
		return __seterr(-ENOMEM);
	if ((e->ep = sys_endpoint_create()) < 0) {
		long err = e->ep;
		free(e);
		return __seterr(err);
	}
	e->owner = __atomic_fetch_add(&next_owner, 1, __ATOMIC_RELAXED) & 0xffffff;
	struct ofile *of = __ofile_new(OF_EPOLL, e->ep, 0);
	int fd = of ? __fd_install(of, 0) : -ENOMEM;
	if (fd < 0) {
		free(of);
		__epoll_free(e);
		return __seterr(fd);
	}
	of->epoll = e;
	return fd;
}

int epoll_create(int size)
{
	return size <= 0 ? __seterr(-EINVAL) : epoll_create1(0);
}

static struct epoll *get_epoll(int epfd)
{
	struct ofile *of = __fd_get(epfd);
	return of && of->type == OF_EPOLL ? of->epoll : NULL;
}

int epoll_ctl(int epfd, int op, int fd, struct epoll_event *event)
{
	struct epoll *e = get_epoll(epfd);
	struct ofile *of = __fd_get(fd);

	if (!e || !of)
		return __seterr(-EBADF);
	if (of->type == OF_EPOLL)
		return __seterr(-EINVAL);       /* (no sets of sets) */
	bool member = e->members & BIT(fd);
	switch (op) {
	case EPOLL_CTL_ADD:
	case EPOLL_CTL_MOD:
		if (member != (op == EPOLL_CTL_MOD))
			return __seterr(member ? -EEXIST : -ENOENT);
		if (!event)
			return __seterr(-EFAULT);
		e->ev[fd] = *event;
		e->members |= BIT(fd);
		e->recheck |= BIT(fd);          /* asked, and watched, at the next wait */
		e->off &= ~BIT(fd);
		return 0;
	case EPOLL_CTL_DEL:
		if (!member)
			return __seterr(-ENOENT);
		e->members &= ~BIT(fd);
		e->recheck &= ~BIT(fd);
		ask(of, 0, 0, watcher(e->owner, fd), 0);        /* the server forgets it */
		return 0;
	default:
		return __seterr(-EINVAL);
	}
}

int epoll_wait(int epfd, struct epoll_event *events, int maxevents, int timeout)
{
	struct epoll *e = get_epoll(epfd);
	if (!e)
		return __seterr(-EBADF);
	if (maxevents <= 0)
		return __seterr(-EINVAL);
	uint64_t deadline = deadline_ms(timeout);
	uint64_t todo = e->recheck;
	e->recheck = 0;

	for (;;) {
		int n = 0;
		for (uint64_t m = todo & e->members & ~e->off; m; m &= m - 1) {
			int fd = __builtin_ctzll(m);
			if (n == maxevents) {
				e->recheck |= m;        /* the rest, next time */
				break;
			}
			struct ofile *of = __fd_get(fd);
			if (!of) {
				e->members &= ~BIT(fd); /* closed */
				continue;
			}
			uint32_t want = e->ev[fd].events;
			unsigned edge = want & EPOLLET ? POLL_EDGE : 0;
			unsigned ready = from_server(ask(of, to_server(want) | edge, BIT(fd),
							 watcher(e->owner, fd), e->ep), want);
			if (!ready)
				continue;               /* (watched now) */
			events[n].events = ready;
			events[n++].data = e->ev[fd].data;
			if (want & EPOLLONESHOT)
				e->off |= BIT(fd);
			else if (!edge)
				e->recheck |= BIT(fd);  /* level: still ready next time? */
		}
		if (n || timeout == 0)
			return n;
		long bits = await(e->ep, deadline);
		if (bits <= 0)
			return bits ? __seterr(bits) : 0;
		todo = bits;
	}
}
