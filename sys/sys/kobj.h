/*
 * Kernel objects and handles.
 *
 * Processes refer to kernel objects (endpoints, processes, device
 * resources, memory objects, the log) through small
 * integer handles, indices into a per-process table, much like file
 * descriptors.  Each handle carries a badge: an opaque value chosen when
 * the handle was minted, which IPC delivers to the receiver so servers
 * can tell their clients apart.  Objects are reference counted; every
 * handle holds one reference.
 *
 * A weak handle (handle_dup with HANDLE_WEAK, <sys/ipc.h>) is one that
 * a watched badge's count leaves out: it reaches what the badge stands
 * for while that lasts, without keeping it.  Copies made from it are
 * ordinary handles again.
 */
#ifndef _SYS_KOBJ_H_
#define _SYS_KOBJ_H_

#include <sys/types.h>

enum kobj_type {
	KOBJ_NONE,
	KOBJ_PROC,
	KOBJ_ENDPOINT,
	KOBJ_DEVRES,                /* device resource, <sys/devres.h> */
	KOBJ_MEMOBJ,                /* memory object, <sys/memobj.h> */
	KOBJ_LOG,                   /* the right to log, <sys/klog.h> */
};

struct kobj {
	enum kobj_type ko_type;
	int ko_refs;
};

struct handle {
	struct kobj *h_obj;         /* NULL: free slot */
	uint64_t h_badge;
	bool h_weak;                /* not counted for a watched badge */
};

struct proc;

void kobj_ref(struct kobj *o);
void kobj_unref(struct kobj *o);

/* Install a new handle (taking a reference); returns its number or -errno. */
int handle_install(struct proc *p, struct kobj *o, uint64_t badge);
int handle_install_weak(struct proc *p, struct kobj *o, uint64_t badge);
/* Look up a handle of the given type (KOBJ_NONE: any); NULL if invalid. */
struct kobj *handle_get(struct proc *p, int h, enum kobj_type type, uint64_t *badge);
int handle_close(struct proc *p, int h);
void handle_close_all(struct proc *p);
/* A copy of each of parent's handles for child, at the same numbers (fork). */
int handle_fork(struct proc *child, struct proc *parent);
/* exec: p's handles become objs (at 1..n); the others are closed. */
int handle_exec(struct proc *p, struct kobj **objs, const uint64_t *badges, int n);

/* Endpoints (kern_ipc.c). */
void endpoint_free(struct kobj *o);
void ipc_notify_obj(struct kobj *ep, uint64_t bits);
bool ipc_endpoint_alive(struct kobj *ep);          /* its owner is still there */
void ipc_handle_opened(struct kobj *o, uint64_t badge);
void ipc_handle_closed(struct proc *p, struct kobj *o, uint64_t badge, bool counted);
void ipc_proc_exit(struct proc *p);
struct thread;
bool ipc_hold_interrupt(struct thread *td);
void ipc_thread_exit(struct thread *td);
/* The process of a caller waiting on the current process for this reply token. */
struct proc *ipc_caller(uint64_t token);

#endif
