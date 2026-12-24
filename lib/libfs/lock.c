/*
 * File locks (FILE_LOCK, see <inix/proto.h>): POSIX record locks, owned
 * by a process, and whole-file locks owned by an open file (flock, and
 * Linux's open file description locks).  The two kinds do not see each
 * other, as on Linux.
 *
 * Locks are kept by inode number.  A request that has to wait is
 * answered later (SERVER_DEFER), when what was in its way is gone.  A
 * process's locks go when it closes the file, or when it dies: we watch
 * the callers that hold or wait for one, and on the notification look
 * for owners that are gone.
 */
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include <inix/sys/sysinfo.h>
#include "lock.h"

#define END     UINT64_MAX      /* (a range to the end of the file) */

struct lock {
	uint64_t ino;
	uint64_t owner;         /* a pid, or LOCK_FILE_OWNER | an open file */
	int32_t pid;            /* who took it (reported by IO_LOCK_GET) */
	int type;               /* IO_LOCK_RD, IO_LOCK_WR */
	uint64_t start, end;    /* [start, end) */
};

struct waiter {
	uint64_t token;         /* the call to answer */
	struct lock want;
};

static struct lock *locks;
static size_t nlocks, maxlocks;
static struct waiter *waiters;
static size_t nwaiters, maxwaiters;

static bool grow(void **v, size_t *max, size_t n, size_t size)
{
	if (n < *max)
		return true;
	size_t nmax = *max ? *max * 2 : 16;
	void *nv = realloc(*v, nmax * size);
	if (!nv)
		return false;
	*v = nv;
	*max = nmax;
	return true;
}

static bool same_kind(uint64_t a, uint64_t b)
{
	return (a & LOCK_FILE_OWNER) == (b & LOCK_FILE_OWNER);
}

/* A lock of another owner (of the same kind) in the way of w. */
static struct lock *conflict(const struct lock *w)
{
	for (size_t i = 0; i < nlocks; i++) {
		struct lock *l = &locks[i];
		if (l->ino == w->ino && l->owner != w->owner && same_kind(l->owner, w->owner) &&
		    l->start < w->end && w->start < l->end &&
		    (l->type == IO_LOCK_WR || w->type == IO_LOCK_WR))
			return l;
	}
	return NULL;
}

static bool add(const struct lock *l)
{
	if (!grow((void **)&locks, &maxlocks, nlocks, sizeof(*locks)))
		return false;
	locks[nlocks++] = *l;
	return true;
}

/*
 * The owner's locks on the inode become w over w's range: those it had
 * there go (or are cut back), and w is added unless it is IO_LOCK_UN.
 */
static long set(const struct lock *w)
{
	/* (Room for the worst case first: one lock cut in two, and w.) */
	if (!grow((void **)&locks, &maxlocks, nlocks + 1, sizeof(*locks)))
		return -ENOLCK;
	for (size_t i = 0; i < nlocks; ) {
		struct lock *l = &locks[i];
		if (l->ino != w->ino || l->owner != w->owner || l->end <= w->start ||
		    w->end <= l->start) {
			i++;
			continue;
		}
		struct lock old = *l;
		locks[i] = locks[--nlocks];     /* (the rest is looked at from i again) */
		if (old.start < w->start) {
			struct lock left = old;
			left.end = w->start;
			add(&left);
		}
		if (w->end < old.end) {
			struct lock right = old;
			right.start = w->end;
			add(&right);
		}
	}
	if (w->type != IO_LOCK_UN && !add(w))
		return -ENOLCK;
	return 0;
}

/* Give the waiters what they wait for, as far as it can be given now. */
static void retry(void)
{
	for (size_t i = 0; i < nwaiters; ) {
		struct waiter *wt = &waiters[i];
		if (conflict(&wt->want)) {
			i++;
			continue;
		}
		struct waiter w = *wt;
		waiters[i] = waiters[--nwaiters];
		long r = set(&w.want);
		struct ipc_msg m = { .w = { r } };
		if (ipc_reply(w.token, &m) < 0 && r == 0) {
			/* The caller gave up waiting (a signal): it has no lock after all. */
			w.want.type = IO_LOCK_UN;
			set(&w.want);
		}
		i = 0;                  /* (what was granted may block others) */
	}
}

static bool alive(int32_t pid)
{
	struct proc_info pi;
	return sys_proc_info(pid - 1, &pi) == pid && !(pi.flags & (PI_EXITING | PI_ZOMBIE));
}

void lock_reap(void)
{
	size_t before = nlocks;
	for (size_t i = 0; i < nlocks; )
		if (!alive(locks[i].pid))
			locks[i] = locks[--nlocks];
		else
			i++;
	for (size_t i = 0; i < nwaiters; )
		if (!alive(waiters[i].want.pid))
			waiters[i] = waiters[--nwaiters];
		else
			i++;
	if (nlocks != before)
		retry();
}

void lock_drop(uint64_t ino, uint64_t owner)
{
	struct lock all = { .ino = ino, .owner = owner, .type = IO_LOCK_UN, .start = 0, .end = END };
	size_t before = nlocks;
	set(&all);
	if (nlocks != before)
		retry();
}

long lock_request(uint64_t ino, uint64_t owner, int32_t pid, int watch_ep,
		  const struct ipc_msg *req, struct ipc_msg *reply)
{
	unsigned op = req->w[0] & IO_LOCK_OP;
	int type = req->w[1];
	uint64_t start = req->w[2], len = req->w[3];
	struct lock w = { ino, owner, pid, type, start, len ? start + len : END };

	if ((type != IO_LOCK_RD && type != IO_LOCK_WR && type != IO_LOCK_UN) ||
	    (len && start + len < start))
		return -EINVAL;
	if (op == IO_LOCK_GET) {
		struct lock *c = type == IO_LOCK_UN ? NULL : conflict(&w);
		reply->w[1] = c ? c->type : IO_LOCK_UN;
		reply->w[2] = c ? c->start : 0;
		reply->w[3] = c && c->end != END ? c->end - c->start : 0;
		return c ? c->pid : 0;
	}
	if (op != IO_LOCK_SET && op != IO_LOCK_WAIT)
		return -EINVAL;
	if (type != IO_LOCK_UN && conflict(&w)) {
		if (op == IO_LOCK_SET)
			return -EAGAIN;
		if (!grow((void **)&waiters, &maxwaiters, nwaiters, sizeof(*waiters)))
			return -ENOLCK;
		waiters[nwaiters++] = (struct waiter){ req->token, w };
		sys_ipc_watch(req->token, watch_ep, 1);         /* (if it dies waiting) */
		return SERVER_DEFER;
	}
	long r = set(&w);
	if (r == 0 && type != IO_LOCK_UN)
		sys_ipc_watch(req->token, watch_ep, 1);         /* (if it dies holding it) */
	if (r == 0 && nwaiters)
		retry();                /* (something may have been let go) */
	return r;
}
