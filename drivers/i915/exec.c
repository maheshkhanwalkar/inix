/*
 * i915's requests that have the GPU work, as Mesa's iris makes them
 * (Linux's i915 uAPI, <drm/i915_drm.h>): what the GPU is and can do
 * (GETPARAM, REG_READ), address spaces (VMs) and contexts, batches run
 * (EXECBUFFER2), and the waits for them: on a buffer (GEM_WAIT,
 * GEM_BUSY) and on a sync object (DRM's syncobjs).
 *
 * QUERY is not answered (its items point at more of the client's
 * memory, which our requests do not carry): Mesa learns the same of a
 * Gen 9 GPU by GETPARAM instead, and uses the render engine alone.
 *
 * Each client has its own: a VM made when it comes (number 1, which
 * context 0 and the contexts it makes use, unless told otherwise), and
 * context 0.  A context is a number and its settings until its first
 * batch, which makes it the engine's (engine.c): its VM is fixed then.
 *
 * A batch's buffers are put at the addresses the client gives (softpin:
 * EXEC_OBJECT_PINNED, which iris always asks for; we have no addresses
 * of our own to give, nor relocations), in its context's VM (vm.c).
 * Requests run in the order made, all clients' in one line (engine.c),
 * so a batch that waits for another's sync object (the fence array)
 * comes after it anyway.
 *
 * A wait is the request put aside (SERVER_DEFER) and answered when the
 * engine has done what it waits for, or its time is up: we look again
 * whenever a request is done (exec_retired), and at the timeouts
 * (engine_timer).
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <drm/i915_drm.h>
#include <inix/drmsrv.h>
#include <inix/pci.h>
#include <inix/server.h>
#include <inix/sys.h>
#include "i915.h"
#include "i915reg.h"

#define ADDR_MASK       ((1ull << 48) - 1)      /* (from iris's canonical addresses) */

/* A context of a client's: its settings, and the engine's once it ran a batch. */
struct context {
	struct engine_ctx *hw;
	uint32_t vm_id;
	uint64_t priority;
	bool recoverable;
};

/* A sync object: the request it waits for, if any (0: one that is done). */
struct syncobj {
	bool fence;
	uint32_t seqno;
};

struct client {
	struct vm **vms;                /* by id - 1 (NULL: none) */
	uint32_t nvms;
	struct context **ctxs;          /* by id (NULL: none) */
	uint32_t nctxs;
	struct syncobj **syncobjs;      /* by handle - 1 */
	uint32_t nsyncobjs;
};

/* Room in a table of pointers for one more: its index, or -1. */
static long slot(void ***t, uint32_t *n)
{
	for (uint32_t i = 0; i < *n; i++)
		if (!(*t)[i])
			return i;
	uint32_t m = *n ? *n * 2 : 8;
	void **p = realloc(*t, m * sizeof(*p));
	if (!p)
		return -1;
	memset(p + *n, 0, (m - *n) * sizeof(*p));
	*t = p;
	long i = *n;
	*n = m;
	return i;
}

static struct client *client_of(struct drm_req *r)
{
	return drm_file_priv(r->file);
}

static struct vm *vm_of(struct client *cl, uint32_t id)
{
	return id && id <= cl->nvms ? cl->vms[id - 1] : NULL;
}

static struct context *ctx_of(struct client *cl, uint32_t id)
{
	return id < cl->nctxs ? cl->ctxs[id] : NULL;
}

static struct syncobj *syncobj_of(struct client *cl, uint32_t h)
{
	return h && h <= cl->nsyncobjs ? cl->syncobjs[h - 1] : NULL;
}

/* A new context, of VM 1: its id, or -errno. */
static long context_new(struct client *cl)
{
	struct context *c = calloc(1, sizeof(*c));
	long id = c ? slot((void ***)&cl->ctxs, &cl->nctxs) : -1;
	if (id < 0) {
		free(c);
		return -ENOMEM;
	}
	c->vm_id = 1;
	c->recoverable = true;
	cl->ctxs[id] = c;
	return id;
}

static void context_free(struct client *cl, uint32_t id)
{
	struct context *c = cl->ctxs[id];
	if (c->hw)
		ctx_put(c->hw);
	free(c);
	cl->ctxs[id] = NULL;
}

/* ------------------------------------------------------ the clients */

int exec_open(struct drm_file *f)
{
	struct client *cl = calloc(1, sizeof(*cl));
	if (!cl)
		return -ENOMEM;
	drm_file_set_priv(f, cl);
	struct vm *vm = vm_new(f);
	long id = vm ? slot((void ***)&cl->vms, &cl->nvms) : -1;
	if (id < 0 || context_new(cl) != 0) {
		if (vm)
			vm_put(vm);
		exec_close(f);
		return -ENOMEM;
	}
	cl->vms[id] = vm;
	return 0;
}

static void waits_forget(struct drm_file *f);

void exec_close(struct drm_file *f)
{
	struct client *cl = drm_file_priv(f);
	if (!cl)
		return;
	waits_forget(f);
	for (uint32_t i = 0; i < cl->nctxs; i++)
		if (cl->ctxs[i])
			context_free(cl, i);
	for (uint32_t i = 0; i < cl->nvms; i++)
		if (cl->vms[i])
			vm_put(cl->vms[i]);     /* (a request's context may hold it a while yet) */
	for (uint32_t i = 0; i < cl->nsyncobjs; i++)
		free(cl->syncobjs[i]);
	free(cl->ctxs);
	free(cl->vms);
	free(cl->syncobjs);
	free(cl);
	drm_file_set_priv(f, NULL);
}

/* The client closed its handle of bo: out of its VMs. */
void exec_bo_close(struct drm_file *f, struct drm_bo *bo)
{
	vm_close(f, bo);
}

/* ----------------------------------------------- what the GPU is */

/*
 * Its slices, their subslices and execution units (EUs), as the fuses
 * say (Linux's gen9_sseu_info_init): a Gen 9 GPU has up to 3 slices of
 * 4 subslices of 8 EUs.  The subslices: slice 0's (Linux's, for
 * SUBSLICE_MASK).
 */
static void sseu(uint32_t *slices, uint32_t *subslices, uint32_t *eus)
{
	gt_get();
	uint32_t fuse2 = rd(FUSE2);
	*slices = (fuse2 & F2_S_ENA_MASK) >> F2_S_ENA_SHIFT;
	*subslices = ~((fuse2 & F2_SS_DIS_MASK) >> F2_SS_DIS_SHIFT) & 0xf;
	*eus = 0;
	for (int s = 0; s < 3; s++) {
		if (!(*slices & 1u << s))
			continue;
		uint32_t dis = rd(EU_DISABLE(s));
		for (int ss = 0; ss < 4; ss++)
			if (*subslices & 1u << ss)
				*eus += 8 - __builtin_popcount((dis >> (ss * 8)) & 0xff);
	}
	gt_put();
}

static long getparam(struct drm_req *r)
{
	struct drm_i915_getparam *g = r->arg;
	int *value = r->out[0];
	uint32_t slices, subslices, eus;
	switch (g->param) {
	case I915_PARAM_CHIPSET_ID:
		*value = i915_dev.device;
		return 0;
	case I915_PARAM_REVISION:
		*value = pci_read8(&i915_dev, 0x08);
		return 0;
	case I915_PARAM_CS_TIMESTAMP_FREQUENCY:
		*value = 12000000;      /* (12 MHz: Gen 9's Core GPUs'; not the Atoms') */
		return 0;
	case I915_PARAM_SLICE_MASK:
	case I915_PARAM_SUBSLICE_MASK:
	case I915_PARAM_EU_TOTAL:
		sseu(&slices, &subslices, &eus);
		*value = g->param == I915_PARAM_SLICE_MASK ? slices :
			 g->param == I915_PARAM_SUBSLICE_MASK ? subslices : eus;
		return 0;
	case I915_PARAM_MMAP_GTT_VERSION:
		*value = 4;             /* (MMAP_OFFSET) */
		return 0;
	case I915_PARAM_HAS_EXEC_SOFTPIN:
	case I915_PARAM_HAS_EXEC_NO_RELOC:
	case I915_PARAM_HAS_EXEC_HANDLE_LUT:
	case I915_PARAM_HAS_EXEC_BATCH_FIRST:
	case I915_PARAM_HAS_EXEC_FENCE_ARRAY:
	case I915_PARAM_HAS_CONTEXT_ISOLATION:
	case I915_PARAM_HAS_WAIT_TIMEOUT:
		*value = 1;
		return 0;
	case I915_PARAM_HUC_STATUS:
	case I915_PARAM_PXP_STATUS:
		return -ENODEV;         /* (no HuC firmware loaded; no protected content) */
	default:
		return -EINVAL;
	}
}

/* A register the client may read: the render engine's timestamp alone, as Linux's list. */
static long reg_read(struct drm_req *r)
{
	struct drm_i915_reg_read *g = r->arg;
	if ((g->offset & ~(uint64_t)I915_REG_READ_8B_WA) != RING_TIMESTAMP(RCS_BASE))
		return -EINVAL;
	gt_get();
	uint32_t hi, lo, again = rd(RING_TIMESTAMP_UDW(RCS_BASE));
	do {                            /* (the upper half again, until it did not move) */
		hi = again;
		lo = rd(RING_TIMESTAMP(RCS_BASE));
		again = rd(RING_TIMESTAMP_UDW(RCS_BASE));
	} while (again != hi);
	gt_put();
	g->val = (uint64_t)hi << 32 | lo;
	return 0;
}

/* ---------------------------------------------- VMs and contexts */

static long vm_create(struct drm_req *r)
{
	struct drm_i915_gem_vm_control *v = r->arg;
	struct client *cl = client_of(r);
	if (v->extensions || v->flags)
		return -EINVAL;
	struct vm *vm = vm_new(r->file);
	long id = vm ? slot((void ***)&cl->vms, &cl->nvms) : -1;
	if (id < 0) {
		if (vm)
			vm_put(vm);
		return -ENOMEM;
	}
	cl->vms[id] = vm;
	v->vm_id = id + 1;
	return 0;
}

static long vm_destroy(struct drm_req *r)
{
	struct drm_i915_gem_vm_control *v = r->arg;
	struct client *cl = client_of(r);
	struct vm *vm = vm_of(cl, v->vm_id);
	if (v->extensions || v->flags)
		return -EINVAL;
	if (!vm)
		return -ENOENT;
	vm_put(vm);                     /* (its contexts hold it still) */
	cl->vms[v->vm_id - 1] = NULL;
	return 0;
}

/* A new context: its id, or -errno. */
static long context_add(struct drm_req *r, uint32_t *ctx_id)
{
	long id = context_new(client_of(r));
	if (id < 0)
		return id;
	*ctx_id = id;
	return 0;
}

/*
 * CONTEXT_CREATE's struct is CREATE_EXT's first half: nothing of the
 * rest is there to look at.
 */
static long context_create(struct drm_req *r)
{
	struct drm_i915_gem_context_create *c = r->arg;
	if (c->pad)
		return -EINVAL;
	return context_add(r, &c->ctx_id);
}

static long context_create_ext(struct drm_req *r)
{
	struct drm_i915_gem_context_create_ext *c = r->arg;
	if (c->flags || c->extensions)
		return -EINVAL;         /* (iris sets each with SETPARAM instead) */
	return context_add(r, &c->ctx_id);
}

static long context_destroy(struct drm_req *r)
{
	struct drm_i915_gem_context_destroy *d = r->arg;
	struct client *cl = client_of(r);
	if (d->pad)
		return -EINVAL;
	if (d->ctx_id == 0 || !ctx_of(cl, d->ctx_id))
		return -ENOENT;
	context_free(cl, d->ctx_id);
	return 0;
}

static long context_getparam(struct drm_req *r)
{
	struct drm_i915_gem_context_param *p = r->arg;
	struct client *cl = client_of(r);
	struct context *c = ctx_of(cl, p->ctx_id);
	if (!c)
		return -ENOENT;
	p->size = 0;
	switch (p->param) {
	case I915_CONTEXT_PARAM_GTT_SIZE:
		p->value = 1ull << 48;
		return 0;
	case I915_CONTEXT_PARAM_VM:
		/* (Linux gives a new id for it each time: one will do.) */
		if (!vm_of(cl, c->vm_id))
			return -ENOENT;
		p->value = c->vm_id;
		return 0;
	case I915_CONTEXT_PARAM_PRIORITY:
		p->value = c->priority;
		return 0;
	case I915_CONTEXT_PARAM_RECOVERABLE:
		p->value = c->recoverable;
		return 0;
	case I915_CONTEXT_PARAM_BANNABLE:
	case I915_CONTEXT_PARAM_PERSISTENCE:
		p->value = 1;
		return 0;
	default:
		return -EINVAL;
	}
}

/*
 * A context's settings.  Its priority and whether it may be recovered
 * after a hang are kept, with no effect yet (one line of requests; no
 * resets).
 */
static long context_setparam(struct drm_req *r)
{
	struct drm_i915_gem_context_param *p = r->arg;
	struct client *cl = client_of(r);
	struct context *c = ctx_of(cl, p->ctx_id);
	if (!c)
		return -ENOENT;
	if (p->size)
		return -EINVAL;
	switch (p->param) {
	case I915_CONTEXT_PARAM_VM:
		if (c->hw)
			return -EINVAL;         /* (fixed once it ran) */
		if (!vm_of(cl, p->value))
			return -ENOENT;
		c->vm_id = p->value;
		return 0;
	case I915_CONTEXT_PARAM_PRIORITY:
		if ((int64_t)p->value > I915_CONTEXT_MAX_USER_PRIORITY ||
		    (int64_t)p->value < I915_CONTEXT_MIN_USER_PRIORITY)
			return -EINVAL;
		c->priority = p->value;
		return 0;
	case I915_CONTEXT_PARAM_RECOVERABLE:
		c->recoverable = p->value != 0;
		return 0;
	case I915_CONTEXT_PARAM_BANNABLE:
	case I915_CONTEXT_PARAM_PERSISTENCE:
	case I915_CONTEXT_PARAM_NO_ERROR_CAPTURE:
		return 0;
	default:
		return -EINVAL;
	}
}

/* (No resets yet: never a batch lost.) */
static long get_reset_stats(struct drm_req *r)
{
	struct drm_i915_reset_stats *s = r->arg;
	struct context *c = ctx_of(client_of(r), s->ctx_id);
	if (s->flags || !c)
		return s->flags ? -EINVAL : -ENOENT;
	/* The engine's resets, and those this context's requests caused (Linux's). */
	s->reset_count = engine_resets();
	s->batch_active = ctx_hangs(c->hw);
	s->batch_pending = 0;
	return 0;
}

/* --------------------------------------------------- running batches */

#define EXEC_FLAGS (I915_EXEC_RING_MASK | I915_EXEC_NO_RELOC | I915_EXEC_HANDLE_LUT | \
		    I915_EXEC_BATCH_FIRST | I915_EXEC_FENCE_ARRAY)

static long execbuffer2(struct drm_req *r)
{
	struct drm_i915_gem_execbuffer2 *e = r->arg;
	struct client *cl = client_of(r);
	const struct drm_i915_gem_exec_object2 *objs = r->in[0];
	const struct drm_i915_gem_exec_fence *fences = r->in[1];
	uint32_t ring = e->flags & I915_EXEC_RING_MASK;
	unsigned nfences = e->flags & I915_EXEC_FENCE_ARRAY ? e->num_cliprects : 0;

	if ((e->flags & ~(uint64_t)EXEC_FLAGS) ||
	    (ring != I915_EXEC_DEFAULT && ring != I915_EXEC_RENDER) ||
	    (!(e->flags & I915_EXEC_FENCE_ARRAY) && e->num_cliprects) ||
	    e->buffer_count == 0 || e->batch_start_offset % 8 || (e->rsvd1 >> 32))
		return -EINVAL;
	struct context *c = ctx_of(cl, (uint32_t)e->rsvd1);
	if (!c)
		return -ENOENT;
	if (ctx_banned(c->hw))
		return -EIO;            /* (it hung the engine: the client makes another) */
	struct vm *vm = vm_of(cl, c->vm_id);
	if (!vm)
		return -ENOENT;

	/* Each sync object waited for has a request (done or not: they run in order). */
	for (unsigned i = 0; i < nfences; i++) {
		struct syncobj *s = syncobj_of(cl, fences[i].handle);
		if (!s || (fences[i].flags & ~(I915_EXEC_FENCE_WAIT | I915_EXEC_FENCE_SIGNAL)))
			return -EINVAL;
		if ((fences[i].flags & I915_EXEC_FENCE_WAIT) && !s->fence)
			return -EINVAL;
	}

	struct drm_bo **bos = malloc(e->buffer_count * sizeof(*bos));
	if (!bos)
		return -ENOMEM;
	long err = 0;
	for (unsigned i = 0; i < e->buffer_count && !err; i++) {
		const struct drm_i915_gem_exec_object2 *o = &objs[i];
		if (!(bos[i] = drm_bo_lookup(r->file, o->handle)))
			err = -ENOENT;
		else if (o->relocation_count || !(o->flags & EXEC_OBJECT_PINNED))
			err = -EINVAL;  /* (softpin alone: iris's way) */
		else
			err = vm_bind(vm, bos[i], o->offset & ADDR_MASK);
	}
	unsigned b = e->flags & I915_EXEC_BATCH_FIRST ? 0 : e->buffer_count - 1;
	if (!err && (e->batch_start_offset >= bos[b]->size ||
		     e->batch_len > bos[b]->size - e->batch_start_offset))
		err = -EINVAL;
	if (!err && !c->hw && !(c->hw = ctx_create(vm)))
		err = -ENOMEM;
	if (!err)
		err = engine_exec(c->hw, (objs[b].offset & ADDR_MASK) + e->batch_start_offset,
				  bos, e->buffer_count);
	if (err < 0) {
		free(bos);
		return err;
	}
	uint32_t s = err;
	for (unsigned i = 0; i < e->buffer_count; i++)
		((struct gem *)bos[i]->priv)->seqno = s;
	for (unsigned i = 0; i < nfences; i++)
		if (fences[i].flags & I915_EXEC_FENCE_SIGNAL)
			*syncobj_of(cl, fences[i].handle) = (struct syncobj){ true, s };
	free(bos);
	return 0;
}

/* ------------------------------------------------------------ waits */

static bool bo_busy(struct drm_bo *bo)
{
	struct gem *g = bo->priv;
	return g->seqno && !engine_done(g->seqno);
}

static long gem_busy(struct drm_req *r)
{
	struct drm_i915_gem_busy *b = r->arg;
	struct drm_bo *bo = drm_bo_lookup(r->file, b->handle);
	if (!bo)
		return -ENOENT;
	/* The render engine (class 0) reads and writes it: Linux's bits for that. */
	b->busy = bo_busy(bo) ? 1u << 16 | 1 : 0;
	return 0;
}

/*
 * A wait put aside: for a buffer's request (GEM_WAIT), or sync objects
 * (SYNCOBJ_WAIT), until deadline (UINT64_MAX: none).
 */
struct waiter {
	struct waiter *next;
	struct drm_file *file;
	uint64_t token, deadline;
	bool syncobjs;
	union {
		struct drm_i915_gem_wait gem;
		struct drm_syncobj_wait sync;
	} arg;
	uint32_t seqno;                 /* GEM_WAIT's */
	uint32_t n, handles[];          /* SYNCOBJ_WAIT's */
};

static struct waiter *waiters;

/* Each sync object's: signalled, or -EINVAL if it is not there (or has no request, if must). */
static int sync_check(struct client *cl, const uint32_t *h, uint32_t n, uint32_t flags,
		      uint32_t *first)
{
	bool all = flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, done = all;
	for (uint32_t i = 0; i < n; i++) {
		struct syncobj *s = syncobj_of(cl, h[i]);
		if (!s || (!s->fence && !(flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT)))
			return -EINVAL;
		bool d = s->fence && (s->seqno == 0 || engine_done(s->seqno));
		if (d && !all) {
			*first = i;
			return 1;
		}
		done = done && d;
	}
	if (done)
		*first = 0;
	return done;
}

/* Is w's wait over: answered (true), or not yet. */
static bool wait_check(struct waiter *w, uint64_t now)
{
	if (!w->syncobjs) {
		if (engine_done(w->seqno)) {
			uint64_t left = w->deadline == UINT64_MAX ? 0 : w->deadline - now;
			w->arg.gem.timeout_ns = w->arg.gem.timeout_ns < 0 ? w->arg.gem.timeout_ns :
						(int64_t)left;
			server_reply(w->token, 0, &w->arg.gem, sizeof(w->arg.gem));
			return true;
		}
	} else {
		int d = sync_check(drm_file_priv(w->file), w->handles, w->n, w->arg.sync.flags,
				   &w->arg.sync.first_signaled);
		if (d < 0) {
			server_reply(w->token, d, NULL, 0);
			return true;
		}
		if (d) {
			server_reply(w->token, 0, &w->arg.sync, sizeof(w->arg.sync));
			return true;
		}
	}
	if (now >= w->deadline) {
		server_reply(w->token, -ETIME, NULL, 0);
		return true;
	}
	return false;
}

void exec_retired(void)
{
	uint64_t now = sys_clock(), soonest = UINT64_MAX;
	for (struct waiter **p = &waiters; *p; ) {
		struct waiter *w = *p;
		if (wait_check(w, now)) {
			*p = w->next;
			free(w);
			continue;
		}
		if (w->deadline < soonest)
			soonest = w->deadline;
		p = &w->next;
	}
	if (soonest != UINT64_MAX)
		engine_timer(soonest);
}

static void waits_forget(struct drm_file *f)
{
	for (struct waiter **p = &waiters; *p; ) {
		struct waiter *w = *p;
		if (w->file == f) {
			*p = w->next;
			free(w);
			continue;
		}
		p = &w->next;
	}
}

/* Put w aside, to be answered by exec_retired. */
static long wait_defer(struct drm_req *r, struct waiter *w)
{
	w->file = r->file;
	w->token = r->token;
	w->next = waiters;
	waiters = w;
	if (w->deadline != UINT64_MAX)
		engine_timer(w->deadline);
	return SERVER_DEFER;
}

/* Wait (at most timeout_ns; negative: for ever) until the GPU is done with the buffer. */
static long gem_wait(struct drm_req *r)
{
	struct drm_i915_gem_wait *g = r->arg;
	struct drm_bo *bo = drm_bo_lookup(r->file, g->bo_handle);
	if (g->flags)
		return -EINVAL;
	if (!bo)
		return -ENOENT;
	if (!bo_busy(bo))
		return 0;               /* (timeout_ns as it was: none of it used) */
	if (g->timeout_ns == 0)
		return -ETIME;
	struct waiter *w = calloc(1, sizeof(*w));
	if (!w)
		return -ENOMEM;
	w->arg.gem = *g;
	w->seqno = ((struct gem *)bo->priv)->seqno;
	w->deadline = g->timeout_ns < 0 ? UINT64_MAX : sys_clock() + g->timeout_ns;
	return wait_defer(r, w);
}

/* ----------------------------------------------------- sync objects */

static long syncobj_create(struct drm_req *r)
{
	struct drm_syncobj_create *c = r->arg;
	struct client *cl = client_of(r);
	if (c->flags & ~DRM_SYNCOBJ_CREATE_SIGNALED)
		return -EINVAL;
	struct syncobj *s = calloc(1, sizeof(*s));
	long i = s ? slot((void ***)&cl->syncobjs, &cl->nsyncobjs) : -1;
	if (i < 0) {
		free(s);
		return -ENOMEM;
	}
	s->fence = c->flags & DRM_SYNCOBJ_CREATE_SIGNALED;
	cl->syncobjs[i] = s;
	c->handle = i + 1;
	return 0;
}

static long syncobj_destroy(struct drm_req *r)
{
	struct drm_syncobj_destroy *d = r->arg;
	struct client *cl = client_of(r);
	if (d->pad)
		return -EINVAL;
	if (!syncobj_of(cl, d->handle))
		return -EINVAL;
	free(cl->syncobjs[d->handle - 1]);
	cl->syncobjs[d->handle - 1] = NULL;
	exec_retired();                 /* (a wait for it is over) */
	return 0;
}

/* Wait until timeout_nsec (CLOCK_MONOTONIC's) for all or any of the sync objects. */
static long syncobj_wait(struct drm_req *r)
{
	struct drm_syncobj_wait *a = r->arg;
	const uint32_t *h = r->in[0];
	struct client *cl = client_of(r);
	if (a->flags & ~(DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT |
			 DRM_SYNCOBJ_WAIT_FLAGS_WAIT_DEADLINE) || a->count_handles == 0)
		return -EINVAL;
	int d = sync_check(cl, h, a->count_handles, a->flags, &a->first_signaled);
	if (d)
		return d < 0 ? d : 0;
	uint64_t now = sys_clock();
	if (a->timeout_nsec <= 0 || (uint64_t)a->timeout_nsec <= now)
		return -ETIME;
	struct waiter *w = calloc(1, sizeof(*w) + a->count_handles * sizeof(uint32_t));
	if (!w)
		return -ENOMEM;
	w->syncobjs = true;
	w->arg.sync = *a;
	w->n = a->count_handles;
	memcpy(w->handles, h, w->n * sizeof(uint32_t));
	w->deadline = a->timeout_nsec == INT64_MAX ? UINT64_MAX : (uint64_t)a->timeout_nsec;
	return wait_defer(r, w);
}

/* RESET: no request; SIGNAL: one that is done. */
static long syncobj_set(struct drm_req *r, bool signal)
{
	struct drm_syncobj_array *a = r->arg;
	const uint32_t *h = r->in[0];
	struct client *cl = client_of(r);
	if (a->pad)
		return -EINVAL;
	for (uint32_t i = 0; i < a->count_handles; i++)
		if (!syncobj_of(cl, h[i]))
			return -EINVAL;
	for (uint32_t i = 0; i < a->count_handles; i++)
		*syncobj_of(cl, h[i]) = (struct syncobj){ signal, 0 };
	if (signal)
		exec_retired();
	return 0;
}

static long syncobj_reset(struct drm_req *r)
{
	return syncobj_set(r, false);
}

static long syncobj_signal(struct drm_req *r)
{
	return syncobj_set(r, true);
}

const struct drm_driver_ioctl i915_exec_ioctls[] = {
	{ DRM_IOCTL_I915_GETPARAM, getparam, DRM_REQ_RENDER },
	{ DRM_IOCTL_I915_REG_READ, reg_read, DRM_REQ_RENDER },
	{ DRM_IOCTL_I915_GEM_VM_CREATE, vm_create, DRM_REQ_RENDER },
	{ DRM_IOCTL_I915_GEM_VM_DESTROY, vm_destroy, DRM_REQ_RENDER },
	{ DRM_IOCTL_I915_GEM_CONTEXT_CREATE, context_create, DRM_REQ_RENDER },
	{ DRM_IOCTL_I915_GEM_CONTEXT_CREATE_EXT, context_create_ext, DRM_REQ_RENDER },
	{ DRM_IOCTL_I915_GEM_CONTEXT_DESTROY, context_destroy, DRM_REQ_RENDER },
	{ DRM_IOCTL_I915_GEM_CONTEXT_GETPARAM, context_getparam, DRM_REQ_RENDER },
	{ DRM_IOCTL_I915_GEM_CONTEXT_SETPARAM, context_setparam, DRM_REQ_RENDER },
	{ DRM_IOCTL_I915_GET_RESET_STATS, get_reset_stats, DRM_REQ_RENDER },
	{ DRM_IOCTL_I915_GEM_EXECBUFFER2, execbuffer2, DRM_REQ_RENDER },
	{ DRM_IOCTL_I915_GEM_BUSY, gem_busy, DRM_REQ_RENDER },
	{ DRM_IOCTL_I915_GEM_WAIT, gem_wait, DRM_REQ_RENDER },
	{ DRM_IOCTL_SYNCOBJ_CREATE, syncobj_create, DRM_REQ_RENDER },
	{ DRM_IOCTL_SYNCOBJ_DESTROY, syncobj_destroy, DRM_REQ_RENDER },
	{ DRM_IOCTL_SYNCOBJ_WAIT, syncobj_wait, DRM_REQ_RENDER },
	{ DRM_IOCTL_SYNCOBJ_RESET, syncobj_reset, DRM_REQ_RENDER },
	{ DRM_IOCTL_SYNCOBJ_SIGNAL, syncobj_signal, DRM_REQ_RENDER },
};
const unsigned i915_exec_nioctls = sizeof(i915_exec_ioctls) / sizeof(i915_exec_ioctls[0]);
