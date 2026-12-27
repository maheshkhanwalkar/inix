/* Per-process handle tables (see <sys/kobj.h>). */
#include <sys/devres.h>
#include <sys/errno.h>
#include <sys/kmem.h>
#include <sys/kobj.h>
#include <sys/memobj.h>
#include <sys/proc.h>
#include <sys/sysproto.h>
#include <sys/systm.h>
#include <machine/frame.h>
#include <lib/libkern/libkern.h>

#define HANDLE_MAX 4096

void proc_free(struct proc *p);

void kobj_ref(struct kobj *o)
{
	o->ko_refs++;
}

void kobj_unref(struct kobj *o)
{
	KASSERT(o->ko_refs > 0);
	if (--o->ko_refs > 0)
		return;
	switch (o->ko_type) {
	case KOBJ_PROC:
		proc_free((struct proc *)o);
		break;
	case KOBJ_ENDPOINT:
		endpoint_free(o);
		break;
	case KOBJ_DEVRES:
		devres_free(o);
		break;
	case KOBJ_MEMOBJ:
		memobj_free(o);
		break;
	case KOBJ_LOG:                  /* (never: the kernel keeps a reference) */
	default:
		panic("kobj_unref: bad object type %d", o->ko_type);
	}
}

/* Grow the table so that index 'need' exists.  Slot 0 is never used. */
static int grow(struct proc *p, int need)
{
	int n = p->p_nhandles ? p->p_nhandles : 16;
	while (n <= need)
		n *= 2;
	if (n > HANDLE_MAX)
		return -EMFILE;
	struct handle *t = kmem_zalloc(n * sizeof(*t));
	if (!t)
		return -ENOMEM;
	if (p->p_handles) {
		memcpy(t, p->p_handles, p->p_nhandles * sizeof(*t));
		kmem_free(p->p_handles, p->p_nhandles * sizeof(*t));
	}
	p->p_handles = t;
	p->p_nhandles = n;
	return 0;
}

static int install(struct proc *p, struct kobj *o, uint64_t badge, bool weak)
{
	int h;
	if (p->p_flags & P_EXITING)
		return -ESRCH;          /* its handles are closed for good */
	for (h = 1; h < p->p_nhandles; h++)
		if (!p->p_handles[h].h_obj)
			break;
	if (h >= p->p_nhandles) {
		int err = grow(p, h);
		if (err)
			return err;
	}
	kobj_ref(o);
	p->p_handles[h] = (struct handle){ .h_obj = o, .h_badge = badge, .h_weak = weak };
	if (!weak)
		ipc_handle_opened(o, badge);
	return h;
}

int handle_install(struct proc *p, struct kobj *o, uint64_t badge)
{
	return install(p, o, badge, false);
}

int handle_install_weak(struct proc *p, struct kobj *o, uint64_t badge)
{
	return install(p, o, badge, true);
}

struct kobj *handle_get(struct proc *p, int h, enum kobj_type type, uint64_t *badge)
{
	if (h <= 0 || h >= p->p_nhandles || !p->p_handles[h].h_obj)
		return NULL;
	struct kobj *o = p->p_handles[h].h_obj;
	if (type != KOBJ_NONE && o->ko_type != type)
		return NULL;
	if (badge)
		*badge = p->p_handles[h].h_badge;
	return o;
}

int handle_close(struct proc *p, int h)
{
	uint64_t badge;
	struct kobj *o = handle_get(p, h, KOBJ_NONE, &badge);
	if (!o)
		return -EBADF;
	bool counted = !p->p_handles[h].h_weak;
	p->p_handles[h].h_obj = NULL;
	ipc_handle_closed(p, o, badge, counted);
	kobj_unref(o);
	return 0;
}

/*
 * Give child (with none yet) a copy of each of parent's handles, at the
 * same number (fork: the child's memory names them so).
 */
int handle_fork(struct proc *child, struct proc *parent)
{
	KASSERT(!child->p_handles);
	if (!parent->p_nhandles)
		return 0;
	int err = grow(child, parent->p_nhandles - 1);
	if (err)
		return err;
	for (int h = 1; h < parent->p_nhandles; h++) {
		struct handle *ph = &parent->p_handles[h];
		if (!ph->h_obj)
			continue;
		kobj_ref(ph->h_obj);
		child->p_handles[h] = *ph;
		if (!ph->h_weak)
			ipc_handle_opened(ph->h_obj, ph->h_badge);
	}
	return 0;
}

/*
 * exec: p's handles become objs[0..n) (with their badges), at 1..n, as a
 * new process's are; the others are closed.  The new are in before the
 * old go, so that a file passed on is never closed in between.
 */
int handle_exec(struct proc *p, struct kobj **objs, const uint64_t *badges, int n)
{
	struct handle *old = p->p_handles;
	int nold = p->p_nhandles, err;

	p->p_handles = NULL;
	p->p_nhandles = 0;
	if (n && (err = grow(p, n))) {
		p->p_handles = old;
		p->p_nhandles = nold;
		return err;
	}
	for (int i = 0; i < n; i++) {
		kobj_ref(objs[i]);
		p->p_handles[i + 1] = (struct handle){ .h_obj = objs[i], .h_badge = badges[i] };
		ipc_handle_opened(objs[i], badges[i]);
	}
	for (int h = 1; h < nold; h++) {
		if (old[h].h_obj) {
			ipc_handle_closed(p, old[h].h_obj, old[h].h_badge, !old[h].h_weak);
			kobj_unref(old[h].h_obj);
		}
	}
	if (old)
		kmem_free(old, nold * sizeof(*old));
	return 0;
}

void handle_close_all(struct proc *p)
{
	for (int h = 1; h < p->p_nhandles; h++)
		if (p->p_handles[h].h_obj)
			handle_close(p, h);
	kmem_free(p->p_handles, p->p_nhandles * sizeof(struct handle));
	p->p_handles = NULL;
	p->p_nhandles = 0;
}

/* ---------------------------------------------------- system calls */

long sys_handle_close(struct trap_frame *f)
{
	return handle_close(curproc, frame_arg(f, 0));
}
