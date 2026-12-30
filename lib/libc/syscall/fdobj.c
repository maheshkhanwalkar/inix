/*
 * timerfd and signalfd: descriptors that no server serves.  (eventfds
 * are the pipe server's, so that they can be shared: see io.c.)
 *
 * A timerfd is a kernel timer that counts its expirations rather than
 * signalling them (SIGEV_COUNT): read takes the count (SYS_timer_take);
 * polling has the kernel notify an endpoint at the next expiration
 * (SYS_timer_watch).  A signalfd is a set of signals, which the process
 * blocks: read takes those pending with sigtimedwait, and polling has
 * the kernel notify an endpoint when one is made pending
 * (SYS_sig_watch).
 *
 * As epoll's servers do, the notifications are hints, sent once: the
 * poller asks again what is ready.  So a watch left behind (by a set the
 * descriptor was taken out of) costs one wakeup, and nothing more.
 *
 * They are the process's own, as Linux's are not: a timerfd in a forked
 * child fails (EINVAL; timers are not inherited), and neither is passed
 * to spawned programs or over sockets.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/sys.h>
#include "fd.h"
#include "lock.h"
#include "lx.h"

#define SIGEV_COUNT 0x100       /* the kernel's (<sys/signal.h>): expirations counted */

struct fdobj {
	volatile int lock[1];
	/* OF_TIMER */
	int timer;                      /* the kernel timer's id */
	pid_t pid;                      /* ... which is this process's */
	/* OF_SIGNAL */
	sigset_t mask;
};

static long install(enum of_type type, struct fdobj *o, int flags)
{
	struct ofile *of = of_new(type, 0, O_RDWR | (flags & O_NONBLOCK));
	if (!of) {
		free(o);
		return -ENOMEM;
	}
	of->obj = o;
	return fd_install(of, 0, flags & O_CLOEXEC);
}

void fdobj_free(struct ofile *of)
{
	struct fdobj *o = of->obj;
	if (of->type == OF_TIMER && o->pid == sys_getpid())
		sys_timer_delete(o->timer);
	free(o);
}

static bool nonblocking(struct ofile *of)
{
	return of_flags(of) & O_NONBLOCK;
}

/* ------------------------------------------------------------ timerfd */

long lx_timerfd_create(int clock, int flags)
{
	if (flags & ~(TFD_CLOEXEC | TFD_NONBLOCK))
		return -EINVAL;
	if (clock != CLOCK_REALTIME && clock != CLOCK_MONOTONIC && clock != CLOCK_BOOTTIME)
		return -EINVAL;         /* (no alarms: nothing suspends) */
	struct fdobj *o = calloc(1, sizeof(*o));
	if (!o)
		return -ENOMEM;
	struct sigevent ev = { .sigev_notify = SIGEV_COUNT };   /* (the kernel's layout) */
	long id = sys_timer_create(clock, &ev);
	if (id < 0) {
		free(o);
		return id == -EAGAIN ? -EMFILE : id;
	}
	o->timer = id;
	o->pid = sys_getpid();
	long fd = install(OF_TIMER, o, (flags & TFD_NONBLOCK ? O_NONBLOCK : 0) |
				       (flags & TFD_CLOEXEC ? O_CLOEXEC : 0));
	if (fd < 0)
		sys_timer_delete(id);
	return fd;
}

/* The timer of fd, with a reference to its file in *ofp. */
static struct fdobj *get_timer(int fd, struct ofile **ofp, long *err)
{
	struct ofile *of = fd_get(fd);
	*err = -EBADF;
	if (of && of->type == OF_TIMER) {
		if (of->obj->pid == sys_getpid()) {
			*ofp = of;
			return of->obj;
		}
		*err = -EINVAL;         /* (a forked child's copy) */
	} else if (of) {
		*err = -EINVAL;
	}
	of_put(of);
	return NULL;
}

long lx_timerfd_settime(int fd, int flags, const struct itimerspec *value,
			struct itimerspec *old)
{
	struct ofile *of;
	long r;
	struct fdobj *o = get_timer(fd, &of, &r);
	if (!o)
		return r;
	/* (No TFD_TIMER_CANCEL_ON_SET: we say when the clock is set by no means.) */
	if (flags & ~TFD_TIMER_ABSTIME)
		r = -EINVAL;
	else
		r = sys_timer_settime(o->timer, flags & TFD_TIMER_ABSTIME ? TIMER_ABSTIME : 0,
				      value, old);
	of_put(of);
	return r;
}

long lx_timerfd_gettime(int fd, struct itimerspec *value)
{
	struct ofile *of;
	long r;
	struct fdobj *o = get_timer(fd, &of, &r);
	if (!o)
		return r;
	r = sys_timer_gettime(o->timer, value);
	of_put(of);
	return r;
}

static long timer_read(struct ofile *of, void *buf, size_t n)
{
	struct fdobj *o = of->obj;
	if (n < 8)
		return -EINVAL;
	if (o->pid != sys_getpid())
		return -EINVAL;
	for (;;) {
		long r = sys_timer_take(o->timer);
		if (r > 0) {
			uint64_t v = r;
			memcpy(buf, &v, 8);
			return 8;
		}
		if (r < 0)
			return r;
		if (nonblocking(of))
			return -EAGAIN;
		/* Wait for the next expiration on the thread's endpoint
		 * (another notification there just has us ask again). */
		int ep = poll_endpoint();
		if (ep < 0)
			return ep;
		r = sys_timer_watch(o->timer, ep, 1);
		if (r > 0)
			continue;
		if (r < 0)
			return r;
		struct ipc_msg m = { 0 };
		do
			r = ipc_recv(ep, &m);
		while (r >= 0 && IPC_LABEL(m.tag) != IPC_LABEL_NOTIFY);
		if (r < 0)
			return r;       /* (a signal: -EINTR) */
	}
}

/* ------------------------------------------------------------ signalfd */

long lx_signalfd4(int fd, const sigset_t *mask, size_t size, int flags)
{
	if (size != _NSIG / 8 || (flags & ~(SFD_CLOEXEC | SFD_NONBLOCK)))
		return -EINVAL;
	sigset_t set;
	memcpy(&set, mask, sizeof(set));
	sigdelset(&set, SIGKILL);
	sigdelset(&set, SIGSTOP);
	if (fd != -1) {                 /* a new set for one we have */
		struct ofile *of = fd_get(fd);
		if (!of)
			return -EBADF;
		long r = -EINVAL;
		if (of->type == OF_SIGNAL) {
			LOCK(of->obj->lock);
			of->obj->mask = set;
			UNLOCK(of->obj->lock);
			r = fd;
		}
		of_put(of);
		return r;
	}
	struct fdobj *o = calloc(1, sizeof(*o));
	if (!o)
		return -ENOMEM;
	o->mask = set;
	return install(OF_SIGNAL, o, (flags & SFD_NONBLOCK ? O_NONBLOCK : 0) |
				     (flags & SFD_CLOEXEC ? O_CLOEXEC : 0));
}

long lx_signalfd(int fd, const sigset_t *mask, size_t size)
{
	return lx_signalfd4(fd, mask, size, 0);
}

static void to_ssi(struct signalfd_siginfo *ssi, const siginfo_t *si)
{
	memset(ssi, 0, sizeof(*ssi));
	ssi->ssi_signo = si->si_signo;
	ssi->ssi_errno = si->si_errno;
	ssi->ssi_code = si->si_code;
	ssi->ssi_pid = si->si_pid;
	ssi->ssi_uid = si->si_uid;
	ssi->ssi_status = si->si_status;
	ssi->ssi_int = si->si_value.sival_int;
	ssi->ssi_ptr = (uintptr_t)si->si_value.sival_ptr;
	ssi->ssi_addr = (uintptr_t)si->si_addr;
	if (si->si_code == SI_TIMER) {
		ssi->ssi_tid = si->si_timerid;
		ssi->ssi_overrun = si->si_overrun;
	}
}

static long signal_read(struct ofile *of, void *buf, size_t n)
{
	struct fdobj *o = of->obj;
	struct timespec now = { 0, 0 };
	size_t done = 0;
	siginfo_t si;
	sigset_t mask;

	if (n < sizeof(struct signalfd_siginfo))
		return -EINVAL;
	LOCK(o->lock);
	mask = o->mask;
	UNLOCK(o->lock);
	while (n - done >= sizeof(struct signalfd_siginfo)) {
		/* The first waits (unless O_NONBLOCK); the rest are those there. */
		bool wait = done == 0 && !nonblocking(of);
		long r = sys_sigtimedwait(&mask, &si, wait ? NULL : &now, _NSIG / 8);
		if (r < 0) {
			if (done)
				break;
			return r;       /* -EAGAIN: none; -EINTR: a signal not in the set */
		}
		struct signalfd_siginfo ssi;
		to_ssi(&ssi, &si);
		memcpy((char *)buf + done, &ssi, sizeof(ssi));
		done += sizeof(ssi);
	}
	return done;
}

static unsigned signal_poll(struct fdobj *o, unsigned events, uint64_t bits, int ep)
{
	LOCK(o->lock);
	sigset_t mask = o->mask;
	UNLOCK(o->lock);
	long r = sys_sig_watch(&mask, _NSIG / 8, ep, bits);
	return r > 0 ? events & EPOLLIN : r < 0 ? EPOLLERR : 0;
}

/* ------------------------------------------------------------ both */

long fdobj_read(struct ofile *of, void *buf, size_t n)
{
	switch (of->type) {
	case OF_TIMER:  return timer_read(of, buf, n);
	case OF_SIGNAL: return signal_read(of, buf, n);
	default:        return -EINVAL;
	}
}

long fdobj_write(struct ofile *of, const void *buf, size_t n)
{
	(void)of, (void)buf, (void)n;
	return -EINVAL;                 /* (neither is written) */
}

unsigned fdobj_poll(struct ofile *of, unsigned events, uint64_t bits, int ep)
{
	struct fdobj *o = of->obj;
	switch (of->type) {
	case OF_TIMER: {
		if (o->pid != sys_getpid())
			return EPOLLERR;
		long r = sys_timer_watch(o->timer, ep, bits);
		return r > 0 ? events & EPOLLIN : r < 0 ? EPOLLERR : 0;
	}
	case OF_SIGNAL:
		return signal_poll(o, events, bits, ep);
	default:
		return EPOLLERR;
	}
}
