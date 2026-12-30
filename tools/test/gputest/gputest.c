/*
 * gputest: Intel's GPU (drivers/i915) through Linux's i915 requests, as
 * Mesa's iris makes them, without Mesa.  Only on a machine that has one
 * (QEMU has none): it says so and passes if there is none.
 *
 *   gputest bo         buffers: made, mapped (each mapping sees what
 *                      the others wrote), tiling, caching, madvise,
 *                      shared as a dma-buf with another client
 *   gputest exec       batches run: stores into buffers through the
 *                      client's address space, in contexts and VMs of
 *                      its own; many (the ring wraps); a batch held by
 *                      a semaphore (busy, waits that time out, then
 *                      done); sync objects
 *   gputest hang       a batch that never ends (a semaphore never
 *                      released): the engine is reset after 5 s, its
 *                      context banned (EIO, and told in its reset
 *                      stats), its next batch not run; another
 *                      context's batch, queued behind it, runs
 *   gputest show       a buffer made so (cached, as the GPU's are)
 *                      drawn and shown, as drmtest's are: left half
 *                      red, right half blue (by the CPU), and a white
 *                      square in the middle (by the GPU); for a minute,
 *                      or "gputest stop"
 *
 * Prints "gputest: N failed".
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>
#include <drm/i915_drm.h>

#define CARD    "/dev/dri/card0"
#define RENDER  "/dev/dri/renderD128"
#define PIDFILE "/tmp/gputest.pid"

static int failures;

static void check(const char *what, bool ok)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		failures++;
}

static int done(void)
{
	printf("gputest: %d failed\n", failures);
	return failures != 0;
}

/* The card is Intel's (its driver is i915)? */
static bool intel(int fd)
{
	char name[16] = "";
	struct drm_version v = { .name = name, .name_len = sizeof(name) - 1 };
	return ioctl(fd, DRM_IOCTL_VERSION, &v) == 0 && strcmp(name, "i915") == 0;
}

static uint32_t create(int fd, uint64_t size)
{
	struct drm_i915_gem_create c = { .size = size };
	return ioctl(fd, DRM_IOCTL_I915_GEM_CREATE, &c) == 0 ? c.handle : 0;
}

static void *map(int fd, uint32_t handle, uint64_t size, uint32_t how)
{
	struct drm_i915_gem_mmap_offset m = { .handle = handle, .flags = how };
	if (ioctl(fd, DRM_IOCTL_I915_GEM_MMAP_OFFSET, &m) < 0)
		return NULL;
	void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, m.offset);
	return p == MAP_FAILED ? NULL : p;
}

static void gem_close(int fd, uint32_t handle)
{
	struct drm_gem_close c = { .handle = handle };
	ioctl(fd, DRM_IOCTL_GEM_CLOSE, &c);
}

/* ------------------------------------------------------------ batches */

#define MI_STORE_DWORD_IMM      (0x20u << 23 | 2)       /* (address in the PPGTT) */
#define MI_SEMAPHORE_WAIT       (0x1cu << 23 | 2)
#define  SEMAPHORE_POLL         (1u << 15)
#define  SEMAPHORE_SAD_EQ_SDD   (4u << 12)              /* until *addr == data */
#define MI_BATCH_BUFFER_END     (0x0au << 23)

/* Where the tests put their buffers, in the client's address space. */
#define BATCH_ADDR      0x100000ull
#define TARGET_ADDR     0x7fff00000000ull       /* (above 4 GiB: 48-bit) */

static uint32_t *store(uint32_t *b, uint64_t addr, uint32_t value)
{
	*b++ = MI_STORE_DWORD_IMM;
	*b++ = (uint32_t)addr;
	*b++ = (uint32_t)(addr >> 32);
	*b++ = value;
	return b;
}

/* Run the batch (first) with the buffers, as iris does: 0 or -errno. */
static int execbuf(int fd, uint32_t ctx, struct drm_i915_gem_exec_object2 *o, unsigned n,
		   struct drm_i915_gem_exec_fence *f, unsigned nf)
{
	for (unsigned i = 0; i < n; i++)
		o[i].flags |= EXEC_OBJECT_PINNED | EXEC_OBJECT_SUPPORTS_48B_ADDRESS;
	struct drm_i915_gem_execbuffer2 e = {
		.buffers_ptr = (uintptr_t)o, .buffer_count = n,
		.flags = I915_EXEC_RENDER | I915_EXEC_NO_RELOC | I915_EXEC_HANDLE_LUT |
			 I915_EXEC_BATCH_FIRST | (nf ? I915_EXEC_FENCE_ARRAY : 0),
		.cliprects_ptr = (uintptr_t)f, .num_cliprects = nf,
		.rsvd1 = ctx,
	};
	return ioctl(fd, DRM_IOCTL_I915_GEM_EXECBUFFER2, &e) < 0 ? -errno : 0;
}

static int gem_wait(int fd, uint32_t handle, int64_t ns)
{
	struct drm_i915_gem_wait w = { .bo_handle = handle, .timeout_ns = ns };
	return ioctl(fd, DRM_IOCTL_I915_GEM_WAIT, &w) < 0 ? -errno : 0;
}

static bool busy(int fd, uint32_t handle)
{
	struct drm_i915_gem_busy b = { .handle = handle };
	return ioctl(fd, DRM_IOCTL_I915_GEM_BUSY, &b) == 0 && b.busy != 0;
}

static uint32_t syncobj(int fd)
{
	struct drm_syncobj_create c = { 0 };
	return ioctl(fd, DRM_IOCTL_SYNCOBJ_CREATE, &c) < 0 ? 0 : c.handle;
}

static int syncobj_wait(int fd, uint32_t *h, unsigned n, int64_t abs_ns, uint32_t flags)
{
	struct drm_syncobj_wait w = { .handles = (uintptr_t)h, .count_handles = n,
				      .timeout_nsec = abs_ns, .flags = flags };
	return ioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &w) < 0 ? -errno : 0;
}

static int64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000000ll + t.tv_nsec;
}

static uint32_t new_context(int fd, uint32_t vm)
{
	struct drm_i915_gem_context_create c = { 0 };
	if (ioctl(fd, DRM_IOCTL_I915_GEM_CONTEXT_CREATE, &c) < 0)
		return 0;
	struct drm_i915_gem_context_param p = { .ctx_id = c.ctx_id,
						.param = I915_CONTEXT_PARAM_VM, .value = vm };
	return vm && ioctl(fd, DRM_IOCTL_I915_GEM_CONTEXT_SETPARAM, &p) < 0 ? 0 : c.ctx_id;
}

static int exec(int fd)
{
	uint32_t batch = create(fd, 64 * 1024), target = create(fd, 4096);
	uint32_t *b = batch ? map(fd, batch, 64 * 1024, I915_MMAP_OFFSET_WB) : NULL;
	volatile uint32_t *t = target ? map(fd, target, 4096, I915_MMAP_OFFSET_WB) : NULL;
	check("a batch buffer and a target, mapped", b && t);
	if (!b || !t)
		return done();
	struct drm_i915_gem_exec_object2 o[2] = {
		{ .handle = batch, .offset = BATCH_ADDR },
		{ .handle = target, .offset = TARGET_ADDR, .flags = EXEC_OBJECT_WRITE },
	};

	/* A store, in context 0 (VM 1), its end signalling a sync object. */
	uint32_t s = syncobj(fd);
	check("a sync object", s != 0);
	*store(b, TARGET_ADDR + 16, 0xdeadbeef) = MI_BATCH_BUFFER_END;
	struct drm_i915_gem_exec_fence f = { .handle = s, .flags = I915_EXEC_FENCE_SIGNAL };
	int err = execbuf(fd, 0, o, 2, &f, 1);
	check("a batch run (context 0)", err == 0);
	if (err)
		return done();
	check("waited for (GEM_WAIT)", gem_wait(fd, target, 1000000000) == 0);
	check("its store, in the buffer", t[4] == 0xdeadbeef);
	check("not busy then", !busy(fd, target));
	check("its sync object signalled", syncobj_wait(fd, &s, 1, now_ns() + 1000000000, 0) == 0);

	/* The context's VM is 1; a context of VM 1, and one of a VM of its own. */
	struct drm_i915_gem_context_param p = { .ctx_id = 0, .param = I915_CONTEXT_PARAM_VM };
	check("context 0's VM", ioctl(fd, DRM_IOCTL_I915_GEM_CONTEXT_GETPARAM, &p) == 0 &&
	      p.value != 0);
	uint32_t c1 = new_context(fd, p.value);
	*store(b, TARGET_ADDR + 20, 0x1111) = MI_BATCH_BUFFER_END;
	check("a batch in a new context of that VM", c1 && execbuf(fd, c1, o, 2, NULL, 0) == 0 &&
	      gem_wait(fd, target, 1000000000) == 0 && t[5] == 0x1111);
	struct drm_i915_gem_vm_control vc = { 0 };
	check("a new VM", ioctl(fd, DRM_IOCTL_I915_GEM_VM_CREATE, &vc) == 0);
	uint32_t c2 = new_context(fd, vc.vm_id);
	o[1].offset = 0x200000;                 /* (elsewhere in this one) */
	*store(b, 0x200000 + 24, 0x2222) = MI_BATCH_BUFFER_END;
	check("a batch in a context of the new VM", c2 && execbuf(fd, c2, o, 2, NULL, 0) == 0 &&
	      gem_wait(fd, target, 1000000000) == 0 && t[6] == 0x2222);
	o[1].offset = TARGET_ADDR;

	/* Many, more than a ring holds: each stores its number. */
	int bad = 0;
	for (unsigned i = 0; i < 400 && !bad; i++) {
		uint32_t *e = store(b + i * 8, TARGET_ADDR + 512 + (i % 256) * 4, i);
		*e = MI_BATCH_BUFFER_END;
		struct drm_i915_gem_execbuffer2 x = {
			.buffers_ptr = (uintptr_t)o, .buffer_count = 2,
			.batch_start_offset = i * 32,
			.flags = I915_EXEC_RENDER | I915_EXEC_NO_RELOC | I915_EXEC_BATCH_FIRST,
			.rsvd1 = i % 2 ? c1 : 0,
		};
		bad = ioctl(fd, DRM_IOCTL_I915_GEM_EXECBUFFER2, &x) < 0;
	}
	bool all = !bad && gem_wait(fd, target, 2000000000) == 0;
	for (unsigned i = 0; all && i < 256; i++)
		all = t[128 + i] == (i < 144 ? 256 + i : i);    /* (the last of 400 there) */
	check("400 batches, in two contexts, in order", all);

	/* A batch held by a semaphore until we write 1. */
	t[0] = 0;
	t[1] = 0;
	__sync_synchronize();
	uint32_t *e = b;
	*e++ = MI_SEMAPHORE_WAIT | SEMAPHORE_POLL | SEMAPHORE_SAD_EQ_SDD;
	*e++ = 1;
	*e++ = (uint32_t)TARGET_ADDR;
	*e++ = (uint32_t)(TARGET_ADDR >> 32);
	e = store(e, TARGET_ADDR + 4, 2);
	*e = MI_BATCH_BUFFER_END;
	uint32_t s2 = syncobj(fd);
	f = (struct drm_i915_gem_exec_fence){ .handle = s2, .flags = I915_EXEC_FENCE_SIGNAL };
	check("a batch held by a semaphore", execbuf(fd, 0, o, 2, &f, 1) == 0);
	usleep(10000);
	check("busy", busy(fd, target));
	check("GEM_WAIT (0 ns): ETIME", gem_wait(fd, target, 0) == -ETIME);
	int64_t t0 = now_ns();
	err = gem_wait(fd, target, 50000000);
	int64_t took = now_ns() - t0;
	check("GEM_WAIT (50 ms): ETIME, after 50 ms", err == -ETIME && took >= 50000000 &&
	      took < 500000000);
	t0 = now_ns();
	err = syncobj_wait(fd, &s2, 1, t0 + 50000000, 0);
	took = now_ns() - t0;
	check("SYNCOBJ_WAIT (50 ms): ETIME, after 50 ms", err == -ETIME && took >= 50000000 &&
	      took < 500000000);
	uint32_t two[2] = { s, s2 };
	struct drm_syncobj_wait any = { .handles = (uintptr_t)two, .count_handles = 2,
					.timeout_nsec = now_ns() + 1000000000 };
	check("SYNCOBJ_WAIT for any: the first, done", ioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &any) == 0 &&
	      any.first_signaled == 0);
	t[0] = 1;
	__sync_synchronize();
	check("released: GEM_WAIT", gem_wait(fd, target, 1000000000) == 0 && t[1] == 2);
	check("its sync object too (all of both)",
	      syncobj_wait(fd, two, 2, now_ns() + 1000000000, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) == 0);

	/* Sync objects: reset (no request: EINVAL), signalled by hand; waiting for submit. */
	struct drm_syncobj_array a = { .handles = (uintptr_t)&s, .count_handles = 1 };
	check("reset", ioctl(fd, DRM_IOCTL_SYNCOBJ_RESET, &a) == 0 &&
	      syncobj_wait(fd, &s, 1, now_ns() + 1000000, 0) == -EINVAL);
	check("waiting for one submitted: ETIME", syncobj_wait(fd, &s, 1, now_ns() + 1000000,
	      DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT) == -ETIME);
	check("signalled", ioctl(fd, DRM_IOCTL_SYNCOBJ_SIGNAL, &a) == 0 &&
	      syncobj_wait(fd, &s, 1, now_ns() + 1000000, 0) == 0);
	f = (struct drm_i915_gem_exec_fence){ .handle = s, .flags = I915_EXEC_FENCE_WAIT };
	*store(b, TARGET_ADDR + 8, 3) = MI_BATCH_BUFFER_END;
	check("a batch waiting for it", execbuf(fd, 0, o, 2, &f, 1) == 0 &&
	      gem_wait(fd, target, 1000000000) == 0 && t[2] == 3);

	/* What is refused. */
	struct drm_i915_gem_exec_object2 bad_o = { .handle = batch, .offset = BATCH_ADDR };
	struct drm_i915_gem_execbuffer2 x = { .buffers_ptr = (uintptr_t)&bad_o, .buffer_count = 1 };
	check("unpinned: EINVAL", ioctl(fd, DRM_IOCTL_I915_GEM_EXECBUFFER2, &x) < 0 &&
	      errno == EINVAL);
	x.rsvd1 = 99;
	bad_o.flags = EXEC_OBJECT_PINNED;
	check("no such context: ENOENT", ioctl(fd, DRM_IOCTL_I915_GEM_EXECBUFFER2, &x) < 0 &&
	      errno == ENOENT);
	struct drm_i915_gem_context_destroy d = { .ctx_id = c2 };
	check("a context destroyed", ioctl(fd, DRM_IOCTL_I915_GEM_CONTEXT_DESTROY, &d) == 0);
	gem_close(fd, target);
	gem_close(fd, batch);
	return done();
}

static int hang(int fd)
{
	uint32_t batch[3], target = create(fd, 4096);
	uint32_t *b[3];
	volatile uint32_t *t = target ? map(fd, target, 4096, I915_MMAP_OFFSET_WB) : NULL;
	for (int i = 0; i < 3; i++) {
		batch[i] = create(fd, 4096);
		b[i] = batch[i] ? map(fd, batch[i], 4096, I915_MMAP_OFFSET_WB) : NULL;
		check("a batch buffer, mapped", b[i] != NULL);
		if (!b[i])
			return done();
	}
	check("a target, mapped", t != NULL);
	uint32_t hung = new_context(fd, 0), other = new_context(fd, 0);
	check("two contexts", hung && other);
	if (!t || !hung || !other)
		return done();
	t[0] = t[1] = t[2] = t[3] = 0;
	__sync_synchronize();

	/* Waits for 1 at the target's start, which no one writes. */
	uint32_t *e = b[0];
	*e++ = MI_SEMAPHORE_WAIT | SEMAPHORE_POLL | SEMAPHORE_SAD_EQ_SDD;
	*e++ = 1;
	*e++ = (uint32_t)TARGET_ADDR;
	*e++ = (uint32_t)(TARGET_ADDR >> 32);
	*e = MI_BATCH_BUFFER_END;
	*store(b[1], TARGET_ADDR + 4, 1) = MI_BATCH_BUFFER_END;
	*store(b[2], TARGET_ADDR + 8, 2) = MI_BATCH_BUFFER_END;
	struct drm_i915_gem_exec_object2 o[3][2];
	for (int i = 0; i < 3; i++) {
		o[i][0] = (struct drm_i915_gem_exec_object2){ .handle = batch[i],
							      .offset = BATCH_ADDR + i * 4096 };
		o[i][1] = (struct drm_i915_gem_exec_object2){ .handle = target, .offset = TARGET_ADDR,
							      .flags = EXEC_OBJECT_WRITE };
	}
	check("a batch that never ends", execbuf(fd, hung, o[0], 2, NULL, 0) == 0);
	check("another of its context, behind it", execbuf(fd, hung, o[1], 2, NULL, 0) == 0);
	check("another context's, behind them", execbuf(fd, other, o[2], 2, NULL, 0) == 0);
	int64_t t0 = now_ns();
	int err = gem_wait(fd, target, 20000000000ll);
	int64_t took = now_ns() - t0;
	printf("gputest: waited %lld ms\n", (long long)(took / 1000000));
	check("all done, after the engine is reset (about 5 s)", err == 0 &&
	      took > 3000000000ll && took < 10000000000ll);
	check("the hung context's next batch: not run", t[1] == 0);
	check("the other's: run", t[2] == 2);

	struct drm_i915_reset_stats rs = { .ctx_id = hung };
	check("the hung context's reset stats: a reset, one of its batches",
	      ioctl(fd, DRM_IOCTL_I915_GET_RESET_STATS, &rs) == 0 && rs.reset_count >= 1 &&
	      rs.batch_active == 1);
	rs = (struct drm_i915_reset_stats){ .ctx_id = other };
	check("the other's: none of its batches",
	      ioctl(fd, DRM_IOCTL_I915_GET_RESET_STATS, &rs) == 0 && rs.batch_active == 0);
	check("the hung context: banned (EIO)", execbuf(fd, hung, o[1], 2, NULL, 0) == -EIO);
	*store(b[2], TARGET_ADDR + 12, 3) = MI_BATCH_BUFFER_END;
	check("the other runs on", execbuf(fd, other, o[2], 2, NULL, 0) == 0 &&
	      gem_wait(fd, target, 1000000000) == 0 && t[3] == 3);
	uint32_t fresh = new_context(fd, 0);
	*store(b[1], TARGET_ADDR + 4, 4) = MI_BATCH_BUFFER_END;
	check("a new context runs", fresh && execbuf(fd, fresh, o[1], 2, NULL, 0) == 0 &&
	      gem_wait(fd, target, 1000000000) == 0 && t[1] == 4);
	return done();
}

static int bo(int fd)
{
	const uint64_t size = 1 << 20;
	uint32_t h = create(fd, size);
	check("a buffer is made", h != 0);
	struct drm_i915_gem_create odd = { .size = 5000 };
	check("its size is rounded up to pages",
	      ioctl(fd, DRM_IOCTL_I915_GEM_CREATE, &odd) == 0 && odd.size == 8192);
	gem_close(fd, odd.handle);
	struct drm_i915_gem_create zero = { .size = 0 };
	check("one of nothing is not", ioctl(fd, DRM_IOCTL_I915_GEM_CREATE, &zero) < 0 &&
	      errno == EINVAL);

	uint32_t *wb = map(fd, h, size, I915_MMAP_OFFSET_WB);
	uint32_t *wc = map(fd, h, size, I915_MMAP_OFFSET_WC);
	check("mapped, write-back and write-combining", wb && wc);
	if (!wb || !wc)
		return done();
	bool zeroed = true;
	for (uint64_t i = 0; i < size / 4; i++)
		zeroed &= wb[i] == 0;
	check("zeroed", zeroed);
	for (uint64_t i = 0; i < size / 4; i++)
		wb[i] = (uint32_t)i * 2654435761u;
	bool same = true;
	for (uint64_t i = 0; i < size / 4; i++)
		same &= wc[i] == (uint32_t)i * 2654435761u;
	check("each mapping sees what the other wrote", same);
	struct drm_i915_gem_mmap_offset gtt = { .handle = h, .flags = I915_MMAP_OFFSET_GTT };
	check("not through the aperture", ioctl(fd, DRM_IOCTL_I915_GEM_MMAP_OFFSET, &gtt) < 0);

	struct drm_i915_gem_set_domain sd = { .handle = h, .read_domains = I915_GEM_DOMAIN_CPU,
					      .write_domain = I915_GEM_DOMAIN_CPU };
	check("the CPU's domain", ioctl(fd, DRM_IOCTL_I915_GEM_SET_DOMAIN, &sd) == 0);
	struct drm_i915_gem_set_tiling st = { .handle = h, .tiling_mode = I915_TILING_X,
					      .stride = 512 };
	struct drm_i915_gem_get_tiling gt = { .handle = h };
	check("tiled X, and says so, unswizzled",
	      ioctl(fd, DRM_IOCTL_I915_GEM_SET_TILING, &st) == 0 &&
	      ioctl(fd, DRM_IOCTL_I915_GEM_GET_TILING, &gt) == 0 &&
	      gt.tiling_mode == I915_TILING_X && gt.swizzle_mode == I915_BIT_6_SWIZZLE_NONE);
	struct drm_i915_gem_caching sc = { .handle = h, .caching = I915_CACHING_NONE };
	struct drm_i915_gem_caching gc = { .handle = h };
	check("uncached, and says so", ioctl(fd, DRM_IOCTL_I915_GEM_SET_CACHING, &sc) == 0 &&
	      ioctl(fd, DRM_IOCTL_I915_GEM_GET_CACHING, &gc) == 0 &&
	      gc.caching == I915_CACHING_NONE);
	struct drm_i915_gem_madvise ma = { .handle = h, .madv = I915_MADV_DONTNEED };
	check("not needed, but kept", ioctl(fd, DRM_IOCTL_I915_GEM_MADVISE, &ma) == 0 &&
	      ma.retained == 1);
	struct drm_i915_gem_busy b = { .handle = h, .busy = 1 };
	struct drm_i915_gem_wait w = { .bo_handle = h, .timeout_ns = 1000000 };
	check("idle", ioctl(fd, DRM_IOCTL_I915_GEM_BUSY, &b) == 0 && b.busy == 0 &&
	      ioctl(fd, DRM_IOCTL_I915_GEM_WAIT, &w) == 0);
	struct drm_i915_gem_get_aperture ap = { 0 };
	check("the aperture", ioctl(fd, DRM_IOCTL_I915_GEM_GET_APERTURE, &ap) == 0 &&
	      ap.aper_size >= (256u << 20));
	struct drm_i915_gem_userptr up = { 0 };
	check("no buffers of a client's memory (yet)",
	      ioctl(fd, DRM_IOCTL_I915_GEM_USERPTR, &up) < 0 && errno == ENODEV);
	struct drm_i915_gem_busy none = { .handle = 12345 };
	check("no such buffer", ioctl(fd, DRM_IOCTL_I915_GEM_BUSY, &none) < 0 &&
	      errno == ENOENT);

	/* Shared: the other client sees what this one wrote, and writes back. */
	struct drm_prime_handle ex = { .handle = h, .flags = DRM_CLOEXEC | DRM_RDWR, .fd = -1 };
	int other = open(RENDER, O_RDWR);
	struct drm_prime_handle im = { .fd = -1 };
	if (ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &ex) == 0) {
		im.fd = ex.fd;
		if (other < 0 || ioctl(other, DRM_IOCTL_PRIME_FD_TO_HANDLE, &im) < 0)
			im.handle = 0;
	}
	uint32_t *theirs = im.handle ? map(other, im.handle, size, I915_MMAP_OFFSET_WB) : NULL;
	check("shared with another client", theirs && theirs[1000] == 1000 * 2654435761u);
	if (theirs) {
		theirs[7] = 0xdecafbad;
		check("which writes it", wb[7] == 0xdecafbad);
	}
	if (ex.fd >= 0)
		close(ex.fd);
	if (other >= 0)
		close(other);
	gem_close(fd, h);
	return done();
}

static void hold(void)
{
	FILE *f = fopen(PIDFILE, "w");
	if (f) {
		fprintf(f, "%d\n", getpid());
		fclose(f);
	}
	sleep(60);
	unlink(PIDFILE);
	_exit(0);
}

static int stop(void)
{
	FILE *f = fopen(PIDFILE, "r");
	int pid = 0;
	if (f) {
		if (fscanf(f, "%d", &pid) != 1)
			pid = 0;
		fclose(f);
	}
	check("the picture's holder is there", pid > 0 && kill(pid, SIGTERM) == 0);
	unlink(PIDFILE);
	return done();
}

/* A buffer made as the GPU's are, drawn and shown on the first connected output. */
static int show(int fd)
{
	uint32_t conns[8], crtcs[8], encs[8];
	struct drm_mode_card_res res = { .connector_id_ptr = (uintptr_t)conns,
					 .count_connectors = 8, .crtc_id_ptr = (uintptr_t)crtcs,
					 .count_crtcs = 8, .encoder_id_ptr = (uintptr_t)encs,
					 .count_encoders = 8 };
	if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0) {
		check("the card's resources", false);
		return done();
	}
	struct drm_mode_modeinfo modes[64], mode;
	struct drm_mode_get_connector c = { 0 };
	unsigned i;
	for (i = 0; i < res.count_connectors && i < 8; i++) {
		c = (struct drm_mode_get_connector){ .connector_id = conns[i],
						     .modes_ptr = (uintptr_t)modes, .count_modes = 64 };
		if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) == 0 &&
		    c.connection == 1 && /* (connected) */ c.count_modes > 0)
			break;
	}
	check("a connected output", i < res.count_connectors && i < 8);
	if (i == res.count_connectors || i == 8)
		return done();
	mode = modes[0];
	uint32_t batch = create(fd, 4 << 20);
	uint32_t *b = batch ? map(fd, batch, 4 << 20, I915_MMAP_OFFSET_WB) : NULL;
	check("a batch buffer", b != NULL);
	if (!b)
		return done();
	uint32_t w = mode.hdisplay, h = mode.vdisplay, pitch = (w * 4 + 63) & ~63u;
	uint64_t size = ((uint64_t)pitch * h + 4095) & ~4095ull;
	uint32_t handle = create(fd, size);
	uint32_t *px = handle ? map(fd, handle, size, I915_MMAP_OFFSET_WB) : NULL;
	check("a buffer the size of its mode, mapped", px != NULL);
	if (!px)
		return done();
	for (uint32_t y = 0; y < h; y++)
		for (uint32_t x = 0; x < w; x++) {
			px[y * (pitch / 4) + x] = x < w / 2 ? 0xff0000 : 0x0000ff;
		}
	/* The square, by the GPU: a store for each pixel (the batch: 4 MiB at most). */
	uint32_t side = h / 4 < 256 ? h / 4 : 256, *e = b;
	for (uint32_t y = h / 2 - side / 2; y < h / 2 + side / 2; y++)
		for (uint32_t x = w / 2 - side / 2; x < w / 2 + side / 2; x++)
			e = store(e, TARGET_ADDR + (uint64_t)y * pitch + x * 4, 0xffffff);
	*e = MI_BATCH_BUFFER_END;
	struct drm_i915_gem_exec_object2 o[2] = {
		{ .handle = batch, .offset = BATCH_ADDR },
		{ .handle = handle, .offset = TARGET_ADDR, .flags = EXEC_OBJECT_WRITE },
	};
	check("the square drawn by the GPU", execbuf(fd, 0, o, 2, NULL, 0) == 0 &&
	      gem_wait(fd, handle, 1000000000) == 0 &&
	      px[(h / 2) * (pitch / 4) + w / 2] == 0xffffff &&
	      px[(h / 2 - side / 2) * (pitch / 4) + w / 2 - side / 2] == 0xffffff &&
	      px[(h / 2 + side / 2 - 1) * (pitch / 4) + w / 2 + side / 2 - 1] == 0xffffff &&
	      px[(h / 2 + side / 2) * (pitch / 4) + w / 2] == 0x0000ff);
	struct drm_mode_fb_cmd2 f = { .width = w, .height = h, .pixel_format = DRM_FORMAT_XRGB8888,
				      .handles = { handle }, .pitches = { pitch } };
	check("a framebuffer of it", ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &f) == 0);
	struct drm_mode_crtc set = { .crtc_id = crtcs[i < res.count_crtcs ? i : 0],
				     .fb_id = f.fb_id, .set_connectors_ptr = (uintptr_t)&conns[i],
				     .count_connectors = 1, .mode = mode, .mode_valid = 1 };
	check("shown", ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &set) == 0);
	printf("gputest: on the screen: left red, right blue, a white square between\n");
	fflush(stdout);
	if (fork() == 0)
		hold();
	return done();
}

int main(int argc, char **argv)
{
	if (argc > 1 && strcmp(argv[1], "stop") == 0)
		return stop();
	bool display = argc > 1 && strcmp(argv[1], "show") == 0;
	int fd = open(display ? CARD : RENDER, O_RDWR);
	if (fd < 0 || !intel(fd)) {
		printf("gputest: no Intel GPU here\n");
		return 0;
	}
	if (display)
		return show(fd);
	if (argc > 1 && strcmp(argv[1], "bo") == 0)
		return bo(fd);
	if (argc > 1 && strcmp(argv[1], "exec") == 0)
		return exec(fd);
	if (argc > 1 && strcmp(argv[1], "hang") == 0)
		return hang(fd);
	fprintf(stderr, "usage: gputest bo | exec | hang | show | stop\n");
	return 2;
}
