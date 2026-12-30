/*
 * i915's buffers (GEM objects) as Mesa's iris makes and uses them, by
 * Linux's i915 requests (<drm/i915_drm.h>): made, mapped, and the
 * little more iris asks of them.
 *
 * Whether the GPU is done with a buffer, and waiting until it is, are
 * exec.c's (GEM_BUSY, GEM_WAIT).
 *
 * A buffer is a DMA memory object of ours (MEMOBJ_DMA): its pages are
 * the GPU's to reach for as long as we hold it, and zeroed when made.
 * They are cached as any memory is (write-back), in the clients'
 * mappings too: Gen 9's GPU reaches memory through the CPUs' last
 * level cache (LLC), so what either writes the other sees.  The display
 * does not look in that cache, though.  A buffer made a framebuffer is
 * uncached for the GPU from then on, as Linux's i915 makes it (the
 * entries of its pages in the clients' address spaces: iris draws a
 * buffer it shares, as a framebuffer's is, by what they say), and its
 * lines are written back then, once (gem_scanout): what the GPU draws
 * in it goes to memory.  One the client may map, whose lines the CPU
 * may write, is written back again each time it is shown (gem_show).
 * Dumb buffers (i915.c) are write-combining instead, and never in it.
 *
 * Every mapping is write-back, whatever the client asked for
 * (MMAP_OFFSET's WC, UC): on a GPU with an LLC that only makes it
 * faster, but for what is shown, which is written back.  A buffer has an
 * address in the global GTT only once it is shown (gem_gtt); the GPU's
 * engines reach buffers through a client's own address space (its
 * PPGTT), where the client puts them.
 *
 * What iris asks only to learn of (tiling, caching, madvise) is kept or
 * answered as Linux's would, with no effect: the tiling is the
 * client's to lay out (Gen 9 has no fences for the CPU's mappings, nor
 * bit-6 swizzling), the caching is the LLC's, and buffers are never
 * purged (we hold no buffer the client does not).
 */
#include <errno.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <drm/i915_drm.h>
#include <inix/drmsrv.h>
#include <inix/sys.h>
#include "i915.h"

#define CACHE_LINE      64

/* A new buffer of size bytes (rounded up to pages): its handle for r's client. */
static long gem_create(struct drm_req *r)
{
	struct drm_i915_gem_create *c = r->arg;
	uint64_t size = (c->size + 4095) & ~4095ull;
	if (size == 0 || size > MEMOBJ_MAX || size < c->size)
		return -EINVAL;
	struct drm_bo *bo = drm_bo_new();
	struct gem *g = calloc(1, sizeof(*g));
	long h = bo && g ? sys_memobj_create_dma(size, i915_dma_res) : -ENOMEM;
	if (h < 0) {
		free(bo);
		free(g);
		return h;
	}
	bo->memobj = h;
	bo->size = size;
	bo->priv = g;
	if (!(c->handle = drm_bo_handle(r->file, bo))) {
		drm_bo_put(bo);
		return -ENOMEM;
	}
	c->size = size;
	return 0;
}

static struct drm_bo *lookup(struct drm_req *r, uint32_t handle, struct gem **g)
{
	struct drm_bo *bo = drm_bo_lookup(r->file, handle);
	*g = bo ? bo->priv : NULL;
	return bo;
}

/* Where to mmap a buffer: its one offset, its mapping write-back (above). */
static long gem_mmap_offset(struct drm_req *r)
{
	struct drm_i915_gem_mmap_offset *m = r->arg;
	struct gem *g;
	struct drm_bo *bo = lookup(r, m->handle, &g);
	if (!bo)
		return -ENOENT;
	if (m->extensions || m->flags > I915_MMAP_OFFSET_FIXED)
		return -EINVAL;
	if (m->flags == I915_MMAP_OFFSET_GTT)
		return -ENODEV;         /* (through the aperture: Gen 9 does not need it) */
	g->cpu = true;
	m->offset = bo->offset;
	return 0;
}

/*
 * The CPU will use the buffer (read_domains, and write it if
 * write_domain): Linux waits for the GPU to be done with it first.
 */
static long gem_set_domain(struct drm_req *r)
{
	struct drm_i915_gem_set_domain *d = r->arg;
	struct gem *g;
	if (!lookup(r, d->handle, &g))
		return -ENOENT;
	if (d->write_domain & ~d->read_domains)
		return -EINVAL;
	return 0;
}

static long gem_set_caching(struct drm_req *r)
{
	struct drm_i915_gem_caching *c = r->arg;
	struct gem *g;
	if (!lookup(r, c->handle, &g))
		return -ENOENT;
	if (c->caching > I915_CACHING_DISPLAY)
		return -EINVAL;
	g->caching = c->caching;
	return 0;
}

static long gem_get_caching(struct drm_req *r)
{
	struct drm_i915_gem_caching *c = r->arg;
	struct gem *g;
	if (!lookup(r, c->handle, &g))
		return -ENOENT;
	c->caching = g->wc ? I915_CACHING_NONE : g->caching;
	return 0;
}

static long gem_set_tiling(struct drm_req *r)
{
	struct drm_i915_gem_set_tiling *t = r->arg;
	struct gem *g;
	if (!lookup(r, t->handle, &g))
		return -ENOENT;
	if (t->tiling_mode > I915_TILING_Y ||
	    (t->tiling_mode != I915_TILING_NONE && (t->stride == 0 || t->stride % 128)))
		return -EINVAL;
	g->tiling = t->tiling_mode;
	g->stride = t->tiling_mode == I915_TILING_NONE ? 0 : t->stride;
	t->stride = g->stride;
	t->swizzle_mode = I915_BIT_6_SWIZZLE_NONE;
	return 0;
}

static long gem_get_tiling(struct drm_req *r)
{
	struct drm_i915_gem_get_tiling *t = r->arg;
	struct gem *g;
	if (!lookup(r, t->handle, &g))
		return -ENOENT;
	t->tiling_mode = g->tiling;
	t->swizzle_mode = t->phys_swizzle_mode = I915_BIT_6_SWIZZLE_NONE;
	return 0;
}

/* (Never purged: whatever is advised, the pages are there.) */
static long gem_madvise(struct drm_req *r)
{
	struct drm_i915_gem_madvise *m = r->arg;
	struct gem *g;
	if (!lookup(r, m->handle, &g))
		return -ENOENT;
	if (m->madv != I915_MADV_WILLNEED && m->madv != I915_MADV_DONTNEED)
		return -EINVAL;
	m->retained = 1;
	return 0;
}

/* The global GTT's size: what a client may have there, which is nothing of its own. */
static long gem_get_aperture(struct drm_req *r)
{
	struct drm_i915_gem_get_aperture *a = r->arg;
	a->aper_size = a->aper_available_size = i915_gtt_size;
	return 0;
}

/* (A client's own memory as a buffer: not done.  ENODEV says so, as Linux's without it.) */
static long gem_userptr(struct drm_req *r)
{
	(void)r;
	return -ENODEV;
}

const struct drm_driver_ioctl i915_gem_ioctls[] = {
	{ DRM_IOCTL_I915_GEM_CREATE, gem_create, DRM_REQ_RENDER },
	{ DRM_IOCTL_I915_GEM_MMAP_OFFSET, gem_mmap_offset, DRM_REQ_RENDER },
	{ DRM_IOCTL_I915_GEM_SET_DOMAIN, gem_set_domain, DRM_REQ_RENDER },
	{ DRM_IOCTL_I915_GEM_SET_CACHING, gem_set_caching, DRM_REQ_RENDER },
	{ DRM_IOCTL_I915_GEM_GET_CACHING, gem_get_caching, DRM_REQ_RENDER },
	{ DRM_IOCTL_I915_GEM_SET_TILING, gem_set_tiling, DRM_REQ_RENDER },
	{ DRM_IOCTL_I915_GEM_GET_TILING, gem_get_tiling, DRM_REQ_RENDER },
	{ DRM_IOCTL_I915_GEM_MADVISE, gem_madvise, DRM_REQ_RENDER },
	{ DRM_IOCTL_I915_GEM_GET_APERTURE, gem_get_aperture, DRM_REQ_RENDER },
	{ DRM_IOCTL_I915_GEM_USERPTR, gem_userptr, DRM_REQ_RENDER },
};
const unsigned i915_gem_nioctls = sizeof(i915_gem_ioctls) / sizeof(i915_gem_ioctls[0]);

/* The buffer's address in the global GTT, given it now if need be: 0 if there is no room. */
uint32_t gem_gtt(struct drm_bo *bo)
{
	struct gem *g = bo->priv;
	if (!g->gtt)
		g->gtt = gtt_map(bo->memobj, bo->size);
	return g->gtt;
}

/*
 * Write the buffer's lines back from the caches (the CPUs' and the
 * LLC, which the GPU wrote through) to memory, where the display reads
 * them: a write-combining one is never in them.
 */
void gem_flush(struct drm_bo *bo)
{
	struct gem *g = bo->priv;
	if (g->wc)
		return;
	if (!g->map) {
		long va = sys_vm_map_obj(bo->memobj, 0, bo->size, PROT_READ);
		if (va < 0)
			return;
		g->map = (void *)va;
	}
	for (char *p = g->map, *end = p + bo->size; p < end; p += CACHE_LINE)
		__builtin_ia32_clflush(p);
	__builtin_ia32_mfence();
}

/*
 * The buffer is a framebuffer's: the GPU writes it to memory from now
 * on (its entries uncached: vm.c), and what is in the caches of it now
 * is written back.
 */
void gem_scanout(struct drm_bo *bo)
{
	struct gem *g = bo->priv;
	if (g->wc || g->scanout)
		return;
	g->scanout = true;
	vm_remap(bo);
	gem_flush(bo);
}

/* The display is to read the buffer: its lines written back, if the CPU or the GPU may have cached them. */
void gem_show(struct drm_bo *bo)
{
	struct gem *g = bo->priv;
	if (!g->scanout || g->cpu)
		gem_flush(bo);
}

/*
 * The buffer goes: our mapping of it, if any.  (Its GTT address is
 * i915.c's; it is in no VM: each client's went with its handle.)
 */
void gem_free(struct drm_bo *bo)
{
	struct gem *g = bo->priv;
	if (g->map)
		sys_vm_free(g->map, bo->size);
}
