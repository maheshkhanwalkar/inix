/*
 * vfork: the kernel's fork with FORK_VFORK (kern_fork.c).  The child is
 * a process of its own, with its pid, a copy of our handles, its signal
 * actions and mask, its process group; but it runs on our memory, the
 * very same, while the thread that vforked waits in the kernel until the
 * child has exec'd or exited.
 *
 * What libc keeps in memory is then the child's too, and a vfork child
 * changes some of it, as it sets itself up to exec:
 *
 * - its descriptors: it has a table of its own (fd_vfork_new), a copy of
 *   ours, which only this thread sees, so that our other threads go on
 *   with ours.  The files it opens are in its handle table, not ours:
 *   when it is done, they are forgotten here (fd_vfork_done);
 * - its directory and umask: ours are put back when it is done;
 * - the memory its exec reads or maps the program into: the exec does
 *   not return to free it, so the child holds it (vfork_hold,
 *   vfork_hold_map), and we free or unmap it when it is done.
 *
 * Anything else it changes stays changed (its environment, say): that is
 * vfork's rule, as anywhere.  exit in a child is _exit (exit.c): our
 * atexit handlers and stdio buffers are not its.
 *
 * vfork.S calls vfork_enter before the system call, and vfork_leave
 * after it, in the child (0) and then in the parent.  A child may vfork
 * in turn, each its own context; one thread of a process vforks at a
 * time.
 */
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "fd.h"
#include "lock.h"
#include "lx.h"
#include "pthread_impl.h"

#define NHELD 8

struct vfork_ctx {
	int pid;                        /* (first: vfork.S has the kernel put the pid here) */
	struct vfork_ctx *outer;        /* the context this child was vforked in */
	struct fd_vfork *fds;           /* the child's descriptors */
	char cwd[PATH_MAX];             /* the parent's directory and umask */
	mode_t umask;
	struct {
		void *p;
		size_t maplen;          /* mapped (0: malloc'ed) */
	} held[NHELD];                  /* what the child's exec leaves to free */
};

static struct vfork_ctx *current;       /* the innermost child's, while it runs */
static pthread_t owner;                 /* the thread the children are of */
static volatile int lock[1];            /* one thread's at a time */

/* Are we a vfork child (of this thread)? */
bool vfork_child(void)
{
	return current && __atomic_load_n(&owner, __ATOMIC_RELAXED) == __pthread_self();
}

struct fd_vfork *vfork_fds(void)
{
	return vfork_child() ? current->fds : NULL;
}

/* vfork.S: a context for a child, or NULL (errno set). */
void *vfork_enter(void)
{
	struct vfork_ctx *c = calloc(1, sizeof(*c));
	if (c && !(c->fds = fd_vfork_new())) {
		free(c);
		c = NULL;
	}
	if (!c) {
		errno = ENOMEM;
		return NULL;
	}
	if (!vfork_child()) {
		LOCK(lock);
		__atomic_store_n(&owner, __pthread_self(), __ATOMIC_RELAXED);
	}
	c->outer = current;
	strcpy(c->cwd, __cwd);
	c->umask = lx_umask(0);
	lx_umask(c->umask);
	return c;
}

/*
 * vfork.S, after the system call: r is 0 in the child, which now runs on
 * c; in the parent the child's handle (or a negative errno), the child
 * being done with our memory.  vfork's result.
 */
long vfork_leave(long r, struct vfork_ctx *c)
{
	if (r == 0) {
		current = c;
		return 0;
	}
	current = c->outer;     /* (a child killed early may not have got to c) */
	fd_vfork_done(c->fds);
	strcpy(__cwd, c->cwd);
	lx_umask(c->umask);
	for (int i = 0; i < NHELD; i++) {
		if (c->held[i].maplen)
			lx_munmap(c->held[i].p, c->held[i].maplen);
		else
			free(c->held[i].p);
	}
	if (!current) {
		__atomic_store_n(&owner, 0, __ATOMIC_RELAXED);
		UNLOCK(lock);
	}
	int pid = c->pid;
	free(c);
	if (r < 0) {
		errno = -r;
		return -1;
	}
	child_add(pid, r);
	return pid;
}

/*
 * A child's exec holds malloc'ed memory p (the program read in, its
 * arguments), or a mapping of maplen bytes (the program mapped), while
 * the kernel reads it: if the exec works, the parent frees or unmaps
 * it; if not, vfork_unhold, and the child does itself.  Outside a
 * child, these do nothing.
 */
static void hold(void *p, size_t maplen)
{
	if (!vfork_child() || !p)
		return;
	for (int i = 0; i < NHELD; i++) {
		if (!current->held[i].p) {
			current->held[i].p = p;
			current->held[i].maplen = maplen;
			return;
		}
	}
}

void vfork_hold_map(void *p, size_t maplen)
{
	hold(p, maplen);
}

void vfork_hold(void *p)
{
	hold(p, 0);
}

void vfork_unhold(void *p)
{
	if (!vfork_child() || !p)
		return;
	for (int i = 0; i < NHELD; i++)
		if (current->held[i].p == p)
			current->held[i].p = NULL;
}
