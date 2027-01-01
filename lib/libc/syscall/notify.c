/*
 * inotify: what changes in the file systems, as it happens.
 *
 * An inotify instance is a file of ours (OF_INOTIFY), as an epoll set
 * is: a list of watches, each a handle to a watch kept by the file
 * system of the file watched (FILE_WATCH, <inix/proto.h>), which queues
 * the file's events there as records shaped as struct inotify_event's.
 * A read takes them from each watch in turn, without waiting, and fills
 * in their watch descriptors; with none, it waits as poll does, until a
 * watch says it has some.  Polled (or in an epoll set), the instance
 * asks each of its watches on the poller's behalf, as a set asks its
 * members: the first to have events notifies the poller itself.  A
 * watch added while a poller waits is asked for it too (the instance
 * remembers its last few pollers), so the new watch's events wake it.
 *
 * A file is watched once in an instance: a second watch of it (the same
 * device and inode) changes the first's events and has its descriptor,
 * as on Linux.  A watch ends with IN_IGNORED, queued by its file system
 * (the file deleted, a oneshot watch's event come) or here
 * (inotify_rm_watch, or the file system gone), after which its
 * descriptor is free.  Only file systems built on libfs keep watches:
 * others refuse (EOPNOTSUPP), and GLib, say, then looks every few
 * seconds instead.
 *
 * (Not kept across exec: an instance is in the process's memory, as an
 * epoll set is.  A forked child shares its watches with its parent, as
 * a Linux one shares the instance: whichever reads an event has it.)
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/sys.h>
#include "fd.h"
#include "lock.h"
#include "lx.h"

#define POLLERS         4               /* the pollers remembered */
#define PENDING_MAX     (16 * sizeof(struct inotify_event))

struct watch {
	int wd;
	int handle;                     /* the file system's watch */
	unsigned long long dev, ino;    /* the file's */
	unsigned mask;
};

struct notify {
	volatile int lock[1];
	struct watch *w;
	size_t n, cap;
	size_t next;                    /* the watch a read begins with */
	int last_wd;
	char pending[PENDING_MAX];      /* events of ours (IN_IGNORED), read first */
	size_t plen;
	struct {
		uint64_t bits, id;
		int ep;
	} pollers[POLLERS];
	unsigned npollers;              /* pollers[npollers % POLLERS] is the next to replace */
};

static struct notify *get(int fd, struct ofile **ofp)
{
	struct ofile *of = fd_get(fd);
	if (of && of->type == OF_INOTIFY) {
		*ofp = of;
		return of->notify;
	}
	if (of)
		of_put(of);
	return NULL;
}

long lx_inotify_init1(int flags)
{
	if (flags & ~(IN_NONBLOCK | IN_CLOEXEC))
		return -EINVAL;
	struct notify *nt = calloc(1, sizeof(*nt));
	struct ofile *of = nt ? of_new(OF_INOTIFY, 0, O_RDONLY | (flags & IN_NONBLOCK)) : NULL;
	if (!of) {
		free(nt);
		return -ENOMEM;
	}
	of->notify = nt;
	return fd_install(of, 0, flags & IN_CLOEXEC);
}

long lx_inotify_init(void)
{
	return lx_inotify_init1(0);
}

void notify_free(struct ofile *of)
{
	struct notify *nt = of->notify;
	for (size_t i = 0; i < nt->n; i++)
		sys_handle_close(nt->w[i].handle);
	free(nt->w);
	free(nt);
}

/* fork's child: the lock as free, and the parent's pollers forgotten. */
void notify_atfork(struct ofile *of)
{
	struct notify *nt = of->notify;
	nt->lock[0] = 0;
	nt->npollers = 0;
}

/* Queue an event of ours (lock held); there is room for IN_IGNORED of each removal. */
static void pend(struct notify *nt, int wd, unsigned mask)
{
	if (nt->plen + sizeof(struct inotify_event) > sizeof(nt->pending))
		return;
	struct inotify_event ev = { .wd = wd, .mask = mask };
	memcpy(nt->pending + nt->plen, &ev, sizeof(ev));
	nt->plen += sizeof(ev);
}

/* Tell the pollers remembered that there is something to read (lock held). */
static void wake(struct notify *nt)
{
	unsigned n = nt->npollers < POLLERS ? nt->npollers : POLLERS;
	for (unsigned i = 0; i < n; i++)
		ipc_notify(nt->pollers[i].ep, nt->pollers[i].bits);
}

/* Forget watch i (lock held), with IN_IGNORED for it if 'tell'. */
static void drop(struct notify *nt, size_t i, bool tell)
{
	sys_handle_close(nt->w[i].handle);
	if (tell)
		pend(nt, nt->w[i].wd, IN_IGNORED);
	nt->w[i] = nt->w[--nt->n];
	if (nt->next >= nt->n)
		nt->next = 0;
}

/* Have the watch handle h notify ep with bits when it has events; is it ready now? */
static bool watch_poll(int h, uint64_t bits, uint64_t id, int ep)
{
	struct ipc_msg m = { .tag = FILE_POLL | (bits ? IPC_TAG_HANDLE : 0),
			     .w = { EPOLLIN, bits, id, ep } };
	long r = ipc_rpc(h, &m);
	return r < 0 || (r & EPOLLIN);  /* (an error: a read will say) */
}

long lx_inotify_add_watch(int fd, const char *path, unsigned mask)
{
	struct ofile *of;
	struct notify *nt = get(fd, &of);
	struct ipc_msg m;
	struct io_stat st;
	long r;

	if (!nt)
		return -EBADF;
	if (!(mask & IN_ALL_EVENTS)) {
		of_put(of);
		return -EINVAL;
	}
	/* The file, as opened for reading (which takes permission to read it). */
	int flags = O_RDONLY | (mask & IN_ONLYDIR ? O_DIRECTORY : 0) |
		    (mask & IN_DONT_FOLLOW ? O_NOFOLLOW : 0);
	int file = path_open_handle(path, flags);
	if (file < 0) {
		of_put(of);
		return file == -ELOOP && (mask & IN_DONT_FOLLOW) ? -ENOTDIR : file;
	}
	m = (struct ipc_msg){ .tag = FILE_STAT, .rbuf = &st, .rmax = sizeof(st) };
	if ((r = ipc_rpc(file, &m)) < 0)
		goto out;
	unsigned want = mask & (IN_ALL_EVENTS | IN_ONESHOT);

	LOCK(nt->lock);
	for (size_t i = 0; i < nt->n; i++) {
		struct watch *w = &nt->w[i];
		if (w->dev != st.dev || w->ino != st.ino)
			continue;
		if (mask & IN_MASK_ADD)
			want |= w->mask;
		m = (struct ipc_msg){ .tag = FILE_WATCH, .w = { want } };
		if ((r = ipc_rpc(w->handle, &m)) == 0) {
			w->mask = want;
			r = w->wd;
		}
		UNLOCK(nt->lock);
		goto out;
	}
	if (nt->n == nt->cap) {
		size_t cap = nt->cap ? nt->cap * 2 : 8;
		struct watch *w = realloc(nt->w, cap * sizeof(*w));
		if (!w) {
			UNLOCK(nt->lock);
			r = -ENOMEM;
			goto out;
		}
		nt->w = w;
		nt->cap = cap;
	}
	m = (struct ipc_msg){ .tag = FILE_WATCH, .w = { want } };
	if ((r = ipc_rpc(file, &m)) < 0) {
		UNLOCK(nt->lock);
		if (r == -ENOSYS || r == -EINVAL || r == -EBADF)
			r = -EOPNOTSUPP;        /* (a file system keeping no watches) */
		goto out;
	}
	/* A descriptor not in use: the next, as Linux's, positive and wrapping. */
	int wd = nt->last_wd;
	for (bool used = true; used;) {
		wd = wd == INT_MAX ? 1 : wd + 1;
		used = false;
		for (size_t i = 0; i < nt->n; i++)
			used |= nt->w[i].wd == wd;
	}
	nt->last_wd = wd;
	nt->w[nt->n++] = (struct watch){ wd, m.w[3], st.dev, st.ino, want };
	/* Pollers waiting on the instance wait for the new watch too. */
	unsigned np = nt->npollers < POLLERS ? nt->npollers : POLLERS;
	for (unsigned i = 0; i < np; i++)
		if (watch_poll(m.w[3], nt->pollers[i].bits, nt->pollers[i].id, nt->pollers[i].ep))
			ipc_notify(nt->pollers[i].ep, nt->pollers[i].bits);
	UNLOCK(nt->lock);
	r = wd;
out:
	sys_handle_close(file);
	of_put(of);
	return r;
}

long lx_inotify_rm_watch(int fd, int wd)
{
	struct ofile *of;
	struct notify *nt = get(fd, &of);
	long r = -EINVAL;

	if (!nt)
		return -EBADF;
	LOCK(nt->lock);
	for (size_t i = 0; i < nt->n; i++) {
		if (nt->w[i].wd == wd) {
			drop(nt, i, true);
			wake(nt);
			r = 0;
			break;
		}
	}
	UNLOCK(nt->lock);
	of_put(of);
	return r;
}

/*
 * Take what the watches have, without waiting (lock held): as many
 * whole events as fit in n bytes.  Returns the bytes, or -EINVAL if the
 * first does not fit.
 */
static long take(struct notify *nt, char *buf, size_t n)
{
	size_t done = 0;

	/* Ours first, whole. */
	if (nt->plen) {
		size_t k = nt->plen <= n ? nt->plen : n / sizeof(struct inotify_event) *
						      sizeof(struct inotify_event);
		memcpy(buf, nt->pending, k);
		memmove(nt->pending, nt->pending + k, nt->plen - k);
		nt->plen -= k;
		done = k;
	}
	for (size_t tried = 0; tried < nt->n && done < n; tried++) {
		size_t i = nt->next;
		nt->next = (i + 1) % nt->n;
		struct ipc_msg m = { .tag = FILE_READ, .w = { 0, n - done, IO_NOWAIT },
				     .rbuf = buf + done, .rmax = n - done };
		long r = ipc_rpc(nt->w[i].handle, &m);
		if (r == -EAGAIN)
			continue;
		if (r == -EINVAL) {
			if (done == 0)
				return -EINVAL;        /* (its next event needs more room) */
			break;
		}
		if (r < 0) {
			/* The file system is gone (unmounted, or dead): the watch is over. */
			pend(nt, nt->w[i].wd, IN_UNMOUNT);
			drop(nt, i, true);
			tried--;
			continue;
		}
		/* Their descriptors; a watch over is forgotten (its IN_IGNORED is its last). */
		bool over = false;
		for (size_t k = 0; k + sizeof(struct inotify_event) <= m.rlen;) {
			struct inotify_event *ev = (struct inotify_event *)(buf + done + k);
			ev->wd = ev->mask & IN_Q_OVERFLOW ? -1 : nt->w[i].wd;
			over |= (ev->mask & IN_IGNORED) != 0;
			k += sizeof(*ev) + ev->len;
		}
		done += m.rlen;
		if (over) {
			drop(nt, i, false);
			tried--;
		}
	}
	return done;
}

long notify_read(struct ofile *of, void *buf, size_t n)
{
	struct notify *nt = of->notify;

	if (n < sizeof(struct inotify_event))
		return -EINVAL;
	for (;;) {
		LOCK(nt->lock);
		long r = take(nt, buf, n);
		UNLOCK(nt->lock);
		if (r != 0)
			return r;
		if (of_flags(of) & O_NONBLOCK)
			return -EAGAIN;
		if ((r = wait_readable(of)) < 0)
			return r;
	}
}

/* Which of events (EPOLLIN) is ready; with bits, the watches notify ep when one has events. */
unsigned notify_poll(struct ofile *of, unsigned events, uint64_t bits, uint64_t id, int ep)
{
	struct notify *nt = of->notify;
	bool ready;

	if (!(events & EPOLLIN))
		return 0;
	LOCK(nt->lock);
	if (bits) {
		/* Remembered, for watches added meanwhile: replacing its last, or the oldest. */
		unsigned np = nt->npollers < POLLERS ? nt->npollers : POLLERS, i;
		for (i = 0; i < np && nt->pollers[i].id != id; i++)
			;
		if (i == np)
			i = nt->npollers++ % POLLERS;
		nt->pollers[i].bits = bits;
		nt->pollers[i].id = id;
		nt->pollers[i].ep = ep;
	}
	ready = nt->plen > 0;
	for (size_t i = 0; i < nt->n && !ready; i++)
		ready = watch_poll(nt->w[i].handle, bits, id, ep);
	UNLOCK(nt->lock);
	return ready ? EPOLLIN : 0;
}
