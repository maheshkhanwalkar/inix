/*
 * Synchronous message passing (see <sys/ipc.h> for the model).
 *
 * Messages are never buffered.  A sender that finds no receiver waits
 * on the endpoint with its message still in its own registers (its trap
 * frame); a receiver that finds no sender waits with its buffer
 * description in its registers.  Whoever comes second copies the
 * message straight from one trap frame to the other and, for calls and
 * reply_recv, switches directly to the other thread.
 *
 * A caller waiting for its reply sits on the p_callers queue of the
 * server process.  The reply token names the call: the caller's thread
 * id, and in the upper half how many calls the thread has made, so that
 * a reply (or ipc_cred) for a call given up on, by a caller interrupted
 * or since gone, never reaches the next call the thread makes.  If the
 * server dies, every caller on that queue fails with EPIPE, and so does
 * every sender queued on the server's endpoints.
 *
 * A signal interrupts a call that waits for a receiver, which is then
 * made again as if it had never been sent.  But one the server is
 * working on may have done something already (written, unlinked), and
 * made again it would do it twice: so the interrupt waits until the
 * server thread that took the call answers it or goes back to receive,
 * having put the call aside (SERVER_DEFER) to answer later.  A call put
 * aside has done nothing yet, by the servers' rule (see <inix/server.h>),
 * and the server drops it once it finds its caller gone.  Death does not
 * wait.
 */
#include <sys/devres.h>
#include <sys/errno.h>
#include <sys/intr.h>
#include <sys/ipc.h>
#include <sys/kernel.h>
#include <sys/kmem.h>
#include <sys/kobj.h>
#include <sys/proc.h>
#include <sys/sched.h>
#include <sys/systm.h>
#include <vm/vm_map.h>
#include <machine/frame.h>

struct endpoint {
	struct kobj ep_kobj;            /* must be first */
	struct proc *ep_owner;          /* NULL once the owner is gone */
	struct threadq ep_senders;      /* callers waiting for a receiver */
	struct threadq ep_receivers;    /* owner threads waiting for a message */
	uint64_t ep_notify;             /* pending notification bits */
	LIST_ENTRY(endpoint) ep_link;   /* owner's p_endpoints */
	struct watch *ep_watches;       /* watched badges (see <sys/ipc.h>) */
	bool ep_masked;                 /* a level line of ours is masked */
};

/* A watched badge: how many handles have it (0: released, not yet told). */
struct watch {
	struct watch *w_next;
	uint64_t w_badge;
	long w_count;
};

/* Device interrupts bound to endpoints. */
#define MAX_IRQ_BINDINGS 64

/*
 * An interrupt delivered to an endpoint as notification bits.  A level-
 * triggered line is masked when it fires (it stays raised until the
 * driver has served the device), and unmasked when the driver comes
 * back to receive after taking the notification: by then it has served
 * the device, and if the device wants more the line fires again.
 */
struct irq_binding {
	struct endpoint *ib_ep;         /* NULL: free */
	uint64_t ib_bits;
	int ib_intr;
	bool ib_masked;                 /* a level line, masked since it fired */
	bool ib_told;                   /* ... and its notification taken */
};

static struct irq_binding irq_bindings[MAX_IRQ_BINDINGS];

static void notify(struct endpoint *ep, uint64_t bits);

/* -------------------------------------------------------------- endpoints */

/* The thread a token names, if that call is still its current one. */
static struct thread *token_thread(uint64_t token)
{
	struct thread *c = thread_lookup((uint32_t)token);
	return c && c->td_ipc_token == token ? c : NULL;
}

/* Server thread s has taken caller c's message, from ep. */
static void taken(struct thread *c, struct thread *s, struct endpoint *ep)
{
	c->td_ipc_server = s->td_tid;
	c->td_ipc_taken = s->td_ipc_recvs;
	s->td_ipc_from = ep;
}

bool ipc_hold_interrupt(struct thread *td)
{
	struct thread *s;
	if (td->td_killed || !td->td_ipc_server || !(s = thread_lookup(td->td_ipc_server)) ||
	    s->td_ipc_recvs != td->td_ipc_taken)
		return false;           /* not being served (or dying): interrupt it now */
	td->td_ipc_intr_held = true;
	s->td_ipc_holds = true;
	return true;
}

/* Server thread s is done with the calls it took: interrupt those waiting to be. */
static void release_interrupts(struct thread *s)
{
	if (!s->td_ipc_holds)
		return;
	s->td_ipc_holds = false;
	struct thread *c, *next;
	for (c = TAILQ_FIRST(&s->td_proc->p_callers); c; c = next) {
		next = TAILQ_NEXT(c, td_runq);
		if (c->td_ipc_intr_held && c->td_ipc_server == s->td_tid) {
			c->td_ipc_intr_held = false;
			sched_cancel(c, -EINTR);
		}
	}
}

void ipc_thread_exit(struct thread *td)
{
	release_interrupts(td);
}

static struct endpoint *get_endpoint(int h, uint64_t *badge)
{
	return (struct endpoint *)handle_get(curproc, h, KOBJ_ENDPOINT, badge);
}

static void unbind_irqs(struct endpoint *ep)
{
	for (int i = 0; i < MAX_IRQ_BINDINGS; i++) {
		if (irq_bindings[i].ib_ep == ep) {
			intr_disestablish(irq_bindings[i].ib_intr);
			irq_bindings[i].ib_ep = NULL;
			irq_bindings[i].ib_masked = irq_bindings[i].ib_told = false;
		}
	}
}

/* The owner is gone: nobody will ever receive from ep again. */
static void endpoint_kill(struct endpoint *ep)
{
	struct watch *w;
	unbind_irqs(ep);
	while ((w = ep->ep_watches)) {
		ep->ep_watches = w->w_next;
		kmem_free(w, sizeof(*w));
	}
	LIST_REMOVE(ep, ep_link);
	ep->ep_owner = NULL;
	sched_wake_all(&ep->ep_senders, -EPIPE);
	sched_wake_all(&ep->ep_receivers, -EPIPE);
}

void endpoint_free(struct kobj *o)
{
	struct endpoint *ep = (struct endpoint *)o;
	if (ep->ep_owner)
		endpoint_kill(ep);
	kmem_free(ep, sizeof(*ep));
}

static struct watch *watch_find(struct endpoint *ep, uint64_t badge)
{
	struct watch *w = ep->ep_watches;
	while (w && w->w_badge != badge)
		w = w->w_next;
	return w;
}

/* A handle with this badge was made: count it, if the badge is watched. */
void ipc_handle_opened(struct kobj *o, uint64_t badge)
{
	struct watch *w;
	if (o->ko_type == KOBJ_ENDPOINT && badge &&
	    (w = watch_find((struct endpoint *)o, badge)))
		w->w_count++;
}

/*
 * A handle was closed.  The last with a watched badge tells the owner.
 * And when the owner closes its last handle it can never receive again,
 * so the endpoint dies, even though clients may still hold handles.
 */
void ipc_handle_closed(struct proc *p, struct kobj *o, uint64_t badge, bool counted)
{
	struct endpoint *ep = (struct endpoint *)o;
	struct watch *w;

	if (o->ko_type != KOBJ_ENDPOINT)
		return;
	if (counted && badge && (w = watch_find(ep, badge)) && --w->w_count == 0)
		notify(ep, IPC_NOTIFY_RELEASED);
	if (ep->ep_owner != p)
		return;
	for (int h = 1; h < p->p_nhandles; h++)
		if (p->p_handles[h].h_obj == o)
			return;
	endpoint_kill(ep);
}

void ipc_proc_exit(struct proc *p)
{
	struct endpoint *ep;
	while ((ep = LIST_FIRST(&p->p_endpoints)))
		endpoint_kill(ep);
	sched_wake_all(&p->p_callers, -EPIPE);
}

long sys_endpoint_create(struct trap_frame *f)
{
	struct endpoint *ep = kmem_zalloc(sizeof(*ep));
	if (!ep)
		return -ENOMEM;
	ep->ep_kobj.ko_type = KOBJ_ENDPOINT;
	ep->ep_owner = curproc;
	TAILQ_INIT(&ep->ep_senders);
	TAILQ_INIT(&ep->ep_receivers);
	LIST_INSERT_HEAD(&curproc->p_endpoints, ep, ep_link);

	int h = handle_install(curproc, &ep->ep_kobj, 0);
	if (h < 0)
		endpoint_free(&ep->ep_kobj);
	return h;
}

/*
 * Copy a handle.  Only an unbadged handle (what endpoint_create returns
 * to the owner) can mint a copy with a new badge; copies of a badged
 * handle keep its badge, whatever is asked for.  HANDLE_WEAK makes a
 * weak copy of a badged handle (<sys/kobj.h>).
 */
long sys_handle_dup(struct trap_frame *f)
{
	uint64_t badge, mint = frame_arg(f, 1), flags = frame_arg(f, 2);
	struct kobj *o = handle_get(curproc, frame_arg(f, 0), KOBJ_NONE, &badge);
	if (!o)
		return -EBADF;
	if ((flags & ~(uint64_t)(HANDLE_WATCH | HANDLE_WEAK)) ||
	    (flags == (HANDLE_WATCH | HANDLE_WEAK)) || (!badge && (flags & HANDLE_WEAK)))
		return -EINVAL;
	if (flags & HANDLE_WEAK)
		return handle_install_weak(curproc, o, badge);
	if (!badge && (flags & HANDLE_WATCH)) {
		/* The owner mints a badge to count: from the next handle on. */
		struct endpoint *ep = (struct endpoint *)o;
		if (o->ko_type != KOBJ_ENDPOINT || ep->ep_owner != curproc || !mint)
			return -EINVAL;
		if (!watch_find(ep, mint)) {
			struct watch *w = kmem_zalloc(sizeof(*w));
			if (!w)
				return -ENOMEM;
			*w = (struct watch){ .w_next = ep->ep_watches, .w_badge = mint };
			ep->ep_watches = w;
		}
	}
	return handle_install(curproc, o, badge ? badge : mint);
}

/* (endpoint, uint64_t *badge): the next watched badge that has no handles left. */
long sys_badge_released(struct trap_frame *f)
{
	struct endpoint *ep = get_endpoint(frame_arg(f, 0), NULL);
	struct watch **wp;

	if (!ep)
		return -EBADF;
	if (ep->ep_owner != curproc)
		return -EPERM;
	for (wp = &ep->ep_watches; *wp; wp = &(*wp)->w_next) {
		struct watch *w = *wp;
		if (w->w_count)
			continue;
		if (copyout(&w->w_badge, (void *)frame_arg(f, 1), sizeof(w->w_badge)))
			return -EFAULT;
		*wp = w->w_next;
		kmem_free(w, sizeof(*w));
		return 0;
	}
	return -EAGAIN;
}

/*
 * A process's namespace is a handle to the VFS (share/doc/namespaces.md),
 * which only libc knows to be the one: it says so (SYS_proc_setns), and
 * the VFS asks (SYS_proc_ns), for /proc/N/ns.  The kernel only keeps the
 * handle's number, so the answer is what the handle is when asked.
 */
long sys_proc_setns(struct trap_frame *f)
{
	int h = frame_arg(f, 0);
	if (h && !handle_get(curproc, h, KOBJ_ENDPOINT, NULL))
		return -EBADF;
	curproc->p_ns = h;
	return 0;
}

/* (pid, endpoint, uint64_t *badge): only to the endpoint's owner, and of a handle to it. */
long sys_proc_ns(struct trap_frame *f)
{
	struct endpoint *ep = get_endpoint(frame_arg(f, 1), NULL);
	struct proc *p = proc_find(frame_arg(f, 0));
	uint64_t badge;

	if (!ep)
		return -EBADF;
	if (ep->ep_owner != curproc)
		return -EPERM;
	if (!p || (p->p_flags & (P_EXITING | P_ZOMBIE)))
		return -ESRCH;
	if (!p->p_ns || handle_get(p, p->p_ns, KOBJ_ENDPOINT, &badge) != &ep->ep_kobj)
		return -ENOENT;
	return copyout(&badge, (void *)frame_arg(f, 2), sizeof(badge)) ? -EFAULT : 0;
}

/*
 * (endpoint, handle, uint64_t *badge): which of its badges a handle we
 * were given carries, if it is to an endpoint of ours.  So a server
 * knows a thing of its own when a client hands it back (a file it
 * served, given to another of its requests: a DRM buffer's dma-buf).
 */
long sys_handle_badge(struct trap_frame *f)
{
	struct endpoint *ep = get_endpoint(frame_arg(f, 0), NULL);
	uint64_t badge;

	if (!ep)
		return -EBADF;
	if (ep->ep_owner != curproc)
		return -EPERM;
	if (handle_get(curproc, frame_arg(f, 1), KOBJ_ENDPOINT, &badge) != &ep->ep_kobj)
		return -ENOENT;
	return copyout(&badge, (void *)frame_arg(f, 2), sizeof(badge)) ? -EFAULT : 0;
}

/* --------------------------------------------------------------- transfer */

/*
 * Copy a message from thread 'from' (registers sf) to thread 'to'
 * (registers df): tag, words, bulk data and handle.  'token' and 'badge'
 * are what the receiver learns about the sender.  All of the receiver's
 * inputs are read before its registers are overwritten.
 */
static int transfer(struct thread *from, struct trap_frame *sf,
		    struct thread *to, struct trap_frame *df,
		    uint64_t token, uint64_t badge)
{
	uint64_t tag = FRAME_IPC_TAG(sf) & ~IPC_TAG_TRUNCATED;
	uint64_t mr3 = FRAME_IPC_MR3(sf);
	size_t slen = FRAME_IPC_SLEN(sf), n = 0;

	if (slen) {
		n = MIN(slen, MIN(FRAME_IPC_RMAX(df), IPC_MAX_BULK));
		if (vm_copy(to->td_proc->p_vmspace, FRAME_IPC_RBUF(df),
			    from->td_proc->p_vmspace, FRAME_IPC_SBUF(sf), n))
			return -EFAULT;
		if (n < slen)
			tag |= IPC_TAG_TRUNCATED;
	}
	if (tag & IPC_TAG_HANDLE) {
		uint64_t hbadge;
		struct kobj *o = handle_get(from->td_proc, mr3, KOBJ_NONE, &hbadge);
		if (!o)
			return -EBADF;
		int h = handle_install(to->td_proc, o, hbadge);
		if (h < 0)
			return h;
		mr3 = h;
	}

	FRAME_IPC_TAG(df) = tag;
	FRAME_IPC_MR0(df) = FRAME_IPC_MR0(sf);
	FRAME_IPC_MR1(df) = FRAME_IPC_MR1(sf);
	FRAME_IPC_MR2(df) = FRAME_IPC_MR2(sf);
	FRAME_IPC_MR3(df) = mr3;
	FRAME_IPC_RLEN_OUT(df) = n;
	FRAME_IPC_TOKEN(df) = token;
	FRAME_IPC_BADGE(df) = badge;
	return 0;
}

static void deliver_notification(struct endpoint *ep, struct trap_frame *df)
{
	FRAME_IPC_TAG(df) = IPC_LABEL_NOTIFY;
	FRAME_IPC_MR0(df) = ep->ep_notify;
	FRAME_IPC_MR1(df) = FRAME_IPC_MR2(df) = FRAME_IPC_MR3(df) = 0;
	FRAME_IPC_RLEN_OUT(df) = 0;
	FRAME_IPC_TOKEN(df) = 0;
	FRAME_IPC_BADGE(df) = 0;
	ep->ep_notify = 0;
	if (ep->ep_masked)
		for (int i = 0; i < MAX_IRQ_BINDINGS; i++)
			if (irq_bindings[i].ib_ep == ep && irq_bindings[i].ib_masked)
				irq_bindings[i].ib_told = true;
}

/*
 * The owner of ep is back to receive: its level lines whose
 * notification it took are served, and unmasked.
 */
static void unmask_lines(struct endpoint *ep)
{
	ep->ep_masked = false;
	for (int i = 0; i < MAX_IRQ_BINDINGS; i++) {
		struct irq_binding *b = &irq_bindings[i];
		if (b->ib_ep != ep || !b->ib_masked)
			continue;
		if (b->ib_told) {
			b->ib_masked = b->ib_told = false;
			intr_unmask(b->ib_intr);
		} else {
			ep->ep_masked = true;   /* (not taken yet) */
		}
	}
}

/* ------------------------------------------------------------- operations */

/*
 * Receive on ep into the current thread's registers.  'next' is a thread
 * that was just made ready by a reply: if we have to wait, the processor
 * goes straight to it; otherwise it is simply made runnable.  If nothing
 * comes by 'deadline' (nanouptime; 0: no limit) it fails with ETIMEDOUT.
 */
static int do_recv(struct endpoint *ep, struct trap_frame *f, struct thread *next,
		   uint64_t deadline)
{
	struct thread *td = curthread, *s;
	bool got = false;

	/*
	 * Back where we took calls: those are answered or put aside by
	 * now.  (A receive anywhere else, for a device's notification
	 * say, is in the middle of serving one: its caller's interrupt
	 * still waits, so that it does not make the call again.)
	 */
	if (ep == td->td_ipc_from) {
		td->td_ipc_recvs++;
		release_interrupts(td);
	}
	if (ep->ep_masked)
		unmask_lines(ep);
	while (!got) {
		if (ep->ep_notify) {
			deliver_notification(ep, f);
			got = true;
		} else if ((s = TAILQ_FIRST(&ep->ep_senders))) {
			sched_dequeue(s);
			int err = transfer(s, s->td_frame, td, f, s->td_ipc_token, s->td_ipc_badge);
			if (err) {
				/* The sender's fault: fail its call and try the next one. */
				s->td_wait_result = err;
				sched_wakeup(s);
				continue;
			}
			sched_enqueue(&td->td_proc->p_callers, s);
			taken(s, td, ep);
			got = true;
		} else {
			break;
		}
	}
	if (got) {
		if (next)
			sched_wakeup(next);
		return 0;
	}

	/* Nothing there: wait, letting 'next' have the processor. */
	if (deadline && deadline <= nanouptime()) {
		if (next)
			sched_wakeup(next);
		return -ETIMEDOUT;
	}
	if (thread_interrupted(td)) {
		if (next)
			sched_wakeup(next);
		return -EINTR;
	}
	sched_enqueue(&ep->ep_receivers, td);
	if (deadline) {
		td->td_wait_result = -ETIMEDOUT;        /* unless a message comes */
		sched_timeout(td, deadline);
	}
	if (next)
		return sched_block_to(next);
	sched_block();
	return td->td_wait_result;
}

/*
 * The process of the caller named by a reply token: one of our callers
 * still waiting for the reply, or NULL.
 */
struct proc *ipc_caller(uint64_t token)
{
	struct thread *c = token_thread(token);
	if (!c || c->td_state != TDS_BLOCKED || c->td_waitq != &curproc->p_callers)
		return NULL;
	return c->td_proc;
}

/*
 * Send the reply in the current thread's registers to the caller named
 * by token.  The caller is taken off our p_callers queue but left
 * blocked; it is returned in *caller so the reply_recv path can switch
 * to it directly.
 *
 * A handle in a reply moves: the sender's is closed once the caller has
 * its copy, or if the reply could not be delivered, so a server never
 * has to close what it sent, nor holds on to it meanwhile (which would
 * keep a watched badge from being released).
 */
static int do_reply(uint64_t token, struct trap_frame *f, struct thread **caller)
{
	struct thread *td = curthread;
	struct thread *c = token_thread(token);
	int err = -ESRCH;

	*caller = NULL;
	if (c && c->td_state == TDS_BLOCKED && c->td_waitq == &td->td_proc->p_callers) {
		err = transfer(td, f, c, c->td_frame, 0, 0);
		sched_dequeue(c);
		c->td_wait_result = err;
		*caller = c;
	}
	if (FRAME_IPC_TAG(f) & IPC_TAG_HANDLE)
		handle_close(td->td_proc, FRAME_IPC_MR3(f));    /* (moved, or dropped) */
	return err;
}

static long call(struct thread *td, struct trap_frame *f)
{
	struct thread *r;
	uint64_t badge;
	struct endpoint *ep = get_endpoint(FRAME_IPC_TARGET(f), &badge);

	if (!ep)
		return -EBADF;
	if (!ep->ep_owner)
		return -EPIPE;
	if (ep->ep_owner == td->td_proc)
		return -EDEADLK;        /* would wait for ourselves */

	if ((r = TAILQ_FIRST(&ep->ep_receivers))) {
		/* Fast path: a server thread is waiting.  Run it right away. */
		int err = transfer(td, f, r, r->td_frame, td->td_ipc_token, badge);
		if (err)
			return err;
		sched_dequeue(r);
		r->td_wait_result = 0;
		sched_enqueue(&ep->ep_owner->p_callers, td);
		taken(td, r, ep);
		return sched_block_to(r);
	}

	/* Wait for a receiver; it takes the message from our registers. */
	if (thread_interrupted(td))
		return -EINTR;
	td->td_ipc_badge = badge;
	return sched_wait(&ep->ep_senders);
}

long sys_ipc_call(struct trap_frame *f)
{
	struct thread *td = curthread;

	/* A new token: nothing meant for an earlier call can reach this one. */
	td->td_ipc_token = (uint64_t)++td->td_ipc_calls << 32 | td->td_tid;
	long r = call(td, f);
	td->td_ipc_token = 0;
	td->td_ipc_server = 0;
	td->td_ipc_intr_held = false;
	return r;
}

long sys_ipc_recv(struct trap_frame *f)
{
	struct endpoint *ep = get_endpoint(FRAME_IPC_TARGET(f), NULL);
	if (!ep)
		return -EBADF;
	if (ep->ep_owner != curproc)
		return -EPERM;
	return do_recv(ep, f, NULL, FRAME_IPC_REPLY_TO(f));
}

long sys_ipc_reply(struct trap_frame *f)
{
	struct thread *c;
	int err = do_reply(FRAME_IPC_TARGET(f), f, &c);
	if (c)
		sched_wakeup(c);
	return err;
}

/*
 * The server loop's system call.  A failed reply (the caller died, or
 * gave a bad buffer and was told so) is not the server's problem, so it
 * goes on to receive regardless.
 */
long sys_ipc_reply_recv(struct trap_frame *f)
{
	struct thread *c = NULL;
	struct endpoint *ep = get_endpoint(FRAME_IPC_TARGET(f), NULL);

	if (!ep)
		return -EBADF;
	if (ep->ep_owner != curproc)
		return -EPERM;
	if (FRAME_IPC_REPLY_TO(f))
		do_reply(FRAME_IPC_REPLY_TO(f), f, &c);
	return do_recv(ep, f, c, 0);
}

static void notify(struct endpoint *ep, uint64_t bits)
{
	struct thread *r;

	if (!ep->ep_owner)
		return;
	ep->ep_notify |= bits;
	if ((r = TAILQ_FIRST(&ep->ep_receivers))) {
		deliver_notification(ep, r->td_frame);
		r->td_wait_result = 0;
		sched_wakeup(r);
	}
}

void ipc_notify_obj(struct kobj *o, uint64_t bits)
{
	notify((struct endpoint *)o, bits);
}

bool ipc_endpoint_alive(struct kobj *o)
{
	return ((struct endpoint *)o)->ep_owner != NULL;
}

long sys_ipc_notify(struct trap_frame *f)
{
	struct endpoint *ep = get_endpoint(frame_arg(f, 0), NULL);
	uint64_t bits = frame_arg(f, 1);
	if (!ep)
		return -EBADF;
	if (!ep->ep_owner)
		return -EPIPE;          /* its server is gone */
	if (bits)
		notify(ep, bits);
	return 0;                   /* (no bits: only asking that) */
}

/* ------------------------------------------------------------- interrupts */

static void irq_notify(void *arg)
{
	struct irq_binding *b = arg;
	if (!b->ib_ep)
		return;
	if (intr_mask_level(b->ib_intr)) {
		b->ib_masked = true;
		b->ib_ep->ep_masked = true;
	}
	notify(b->ib_ep, b->ib_bits);
}

/*
 * Find a free binding for interrupt 'irq' (DEVRES_IRQ_MSI: a new MSI
 * vector), which resource 'res' must cover, to deliver to endpoint h.
 * The endpoint need not be ours: the pci server binds for its drivers.
 * The binding goes when the endpoint dies (see unbind_irqs).
 */
static struct irq_binding *new_binding(int res, uint64_t irq, int h, uint64_t bits, int *err)
{
	struct endpoint *ep = get_endpoint(h, NULL);

	*err = devres_check(res, DEVRES_IRQ, irq, 1);
	if (*err)
		return NULL;
	if (!ep)
		*err = -EBADF;
	else if (!ep->ep_owner || !bits)
		*err = -EINVAL;
	if (*err)
		return NULL;
	for (int i = 0; i < MAX_IRQ_BINDINGS; i++) {
		if (!irq_bindings[i].ib_ep) {
			irq_bindings[i].ib_bits = bits;
			return &irq_bindings[i];
		}
	}
	*err = -ENOSPC;
	return NULL;
}

/* (resource, irq line, endpoint, bits) */
long sys_irq_bind(struct trap_frame *f)
{
	int err;
	uint64_t irq = frame_arg(f, 1);
	if (irq >= DEVRES_IRQ_MSI)
		return -EINVAL;
	struct irq_binding *b = new_binding(frame_arg(f, 0), irq, frame_arg(f, 2),
					    frame_arg(f, 3), &err);
	if (!b)
		return err;
	int intr = intr_establish_isa(irq, irq_notify, b);
	if (intr < 0)
		return intr;
	b->ib_intr = intr;
	b->ib_ep = get_endpoint(frame_arg(f, 2), NULL);
	return 0;
}

long sys_irq_bind_msi(struct trap_frame *f)
{
	int err;
	uint64_t msg[2];
	uint32_t data;
	struct irq_binding *b = new_binding(frame_arg(f, 0), DEVRES_IRQ_MSI, frame_arg(f, 1),
					    frame_arg(f, 2), &err);
	if (!b)
		return err;
	int intr = intr_establish_msi(irq_notify, b, &msg[0], &data);
	if (intr < 0)
		return intr;
	msg[1] = data;
	if (copyout(msg, (void *)frame_arg(f, 3), sizeof(msg))) {
		intr_disestablish(intr);
		return -EFAULT;
	}
	b->ib_intr = intr;
	b->ib_ep = get_endpoint(frame_arg(f, 1), NULL);
	return 0;
}
