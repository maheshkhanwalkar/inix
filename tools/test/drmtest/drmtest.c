/*
 * drmtest: the graphics driver, through Linux's DRM interface (its
 * ioctls, as libdrm makes them) at /dev/dri/card0.
 *
 * It asks what the card is and has (version, capabilities, resources,
 * the connector and its modes), makes two dumb buffers the size of the
 * preferred mode, maps them and draws in them: B all yellow; A in four
 * quarters, red, green, blue and white.  It shows B (SETCRTC), flips to
 * A, with an event to read, draws a magenta square in A and says so
 * (DIRTYFB), and a cyan one it does not say: so what is on the screen is
 * A with the magenta square but not the cyan one, which the test case
 * checks in a screendump.  A second open of the card is not the master
 * and may not set modes.
 *
 * Vertical blanks: flips are done at the next (one at a time, their
 * events a frame apart), and WAIT_VBLANK (a query, an event, waiting),
 * CRTC_GET_SEQUENCE and CRTC_QUEUE_SEQUENCE count them.  The cursor: a
 * 64 by 64 buffer shown, moved and hidden, and its plane.
 *
 * Then a child keeps the card open, and so the picture shown, until
 * "drmtest stop" (or a minute).  Prints "drmtest: N failed".
 *
 *   drmtest            the checks; the picture stays
 *   drmtest stop       take it away
 *   drmtest size       the size of the terminal it runs on (the
 *                      console's, which follows the display's)
 *   drmtest prime      a buffer shared as a file (a dma-buf): mapped,
 *                      taken by another client, in another process
 *   drmtest virgl      the host's 3D (virtio-gpu-gl), without Mesa: the
 *                      render node, a capability set, a buffer copied to
 *                      the host and back; then the host clears a texture
 *                      to magenta, which the card takes (PRIME) and
 *                      shows; the picture stays
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <linux/dma-buf.h>
#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>
#include <drm/virtgpu_drm.h>

#define CARD    "/dev/dri/card0"
#define RENDER  "/dev/dri/renderD128"
#define PIDFILE "/tmp/drmtest.pid"

static int failures;

static void check(const char *what, bool ok)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		failures++;
}

static int done(void)
{
	printf("drmtest: %d failed\n", failures);
	return failures != 0;
}

struct buffer {
	uint32_t handle, pitch, fb;
	uint64_t size;
	uint32_t *pixels;
};

static bool make_buffer(int fd, uint32_t w, uint32_t h, struct buffer *b)
{
	struct drm_mode_create_dumb c = { .width = w, .height = h, .bpp = 32 };
	if (ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &c) < 0)
		return false;
	struct drm_mode_map_dumb m = { .handle = c.handle };
	if (ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &m) < 0)
		return false;
	void *p = mmap(NULL, c.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, m.offset);
	if (p == MAP_FAILED)
		return false;
	struct drm_mode_fb_cmd2 f = { .width = w, .height = h, .pixel_format = DRM_FORMAT_XRGB8888,
				      .handles = { c.handle }, .pitches = { c.pitch } };
	if (ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &f) < 0)
		return false;
	*b = (struct buffer){ c.handle, c.pitch, f.fb_id, c.size, p };
	return true;
}

static void fill(struct buffer *b, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h,
		 uint32_t rgb)
{
	for (uint32_t y = y0; y < y0 + h; y++)
		for (uint32_t x = x0; x < x0 + w; x++)
			b->pixels[y * (b->pitch / 4) + x] = rgb;
}

/* The holder: keep the card open until told to go, or a minute. */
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
	for (int i = 0; i < 100 && pid > 0 && kill(pid, 0) == 0; i++)
		usleep(50000);
	check("and goes", pid > 0 && kill(pid, 0) < 0);
	unlink(PIDFILE);
	return done();
}

/* A buffer of the card's, as a dma-buf (HANDLE_TO_FD): its descriptor, or -1. */
static int export(int fd, uint32_t handle, uint32_t flags)
{
	struct drm_prime_handle p = { .handle = handle, .flags = flags, .fd = -1 };
	return ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &p) == 0 ? p.fd : -1;
}

/* A dma-buf's buffer, as a handle of fd's client (FD_TO_HANDLE): 0 if not. */
static uint32_t import(int fd, int buf)
{
	struct drm_prime_handle p = { .fd = buf };
	return ioctl(fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &p) == 0 ? p.handle : 0;
}

/* A dumb buffer's memory, through fd's handle for it (MAP_DUMB). */
static uint32_t *map_dumb(int fd, uint32_t handle, size_t size)
{
	struct drm_mode_map_dumb m = { .handle = handle };
	if (ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &m) < 0)
		return NULL;
	void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, m.offset);
	return p == MAP_FAILED ? NULL : p;
}

/* The next event, of size len, waiting up to a second for it. */
static bool next_event(int fd, void *ev, size_t len)
{
	struct pollfd pfd = { fd, POLLIN, 0 };
	return poll(&pfd, 1, 1000) == 1 && read(fd, ev, len) == (ssize_t)len;
}

static uint64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

static uint64_t ev_ns(const struct drm_event_vblank *ev)
{
	return ev->tv_sec * 1000000000ull + ev->tv_usec * 1000ull;
}

/* Flips a vertical blank apart, and the count of them, with crtc showing a and b. */
static void vblanks(int fd, uint32_t crtc, uint32_t a, uint32_t b)
{
	struct drm_get_cap cap = { .capability = DRM_CAP_VBLANK_HIGH_CRTC };
	check("vertical blanks of any CRTC may be asked for",
	      ioctl(fd, DRM_IOCTL_GET_CAP, &cap) == 0 && cap.value == 1);

	/* Two flips: their events a frame (16.7 ms at 60 Hz) apart. */
	struct drm_mode_crtc_page_flip pf = { .crtc_id = crtc, .fb_id = b,
					      .flags = DRM_MODE_PAGE_FLIP_EVENT, .user_data = 1 };
	struct drm_event_vblank e1, e2;
	bool ok = ioctl(fd, DRM_IOCTL_MODE_PAGE_FLIP, &pf) == 0;
	pf.fb_id = a;
	check("one flip at a time", ok && ioctl(fd, DRM_IOCTL_MODE_PAGE_FLIP, &pf) < 0 &&
	      errno == EBUSY);
	ok = ok && next_event(fd, &e1, sizeof(e1)) && ioctl(fd, DRM_IOCTL_MODE_PAGE_FLIP, &pf) == 0 &&
	     next_event(fd, &e2, sizeof(e2));
	uint64_t gap = ok ? ev_ns(&e2) - ev_ns(&e1) : 0;
	printf("drmtest: flips %llu us apart, blanks %u and %u\n", (unsigned long long)gap / 1000,
	       ok ? e1.sequence : 0, ok ? e2.sequence : 0);
	check("the next done at the next blank, a frame later", ok &&
	      e2.sequence == e1.sequence + 1 && gap > 15000000 && gap < 18500000);
	check("as the clock has it", ok && ev_ns(&e2) <= now_ns() &&
	      now_ns() - ev_ns(&e2) < 1000000000);

	/* WAIT_VBLANK: where the count is; two blanks on, waited for. */
	union drm_wait_vblank wv = { .request = { .type = _DRM_VBLANK_RELATIVE } };
	ok = ioctl(fd, DRM_IOCTL_WAIT_VBLANK, &wv) == 0;
	uint32_t seq = wv.reply.sequence;
	check("WAIT_VBLANK says where the count is", ok && seq >= e2.sequence &&
	      seq - e2.sequence < 100);
	uint64_t t0 = now_ns();
	wv = (union drm_wait_vblank){ .request = { .type = _DRM_VBLANK_RELATIVE, .sequence = 2 } };
	ok = ioctl(fd, DRM_IOCTL_WAIT_VBLANK, &wv) == 0;
	uint64_t waited = now_ns() - t0;
	check("and waits for blanks to come", ok && wv.reply.sequence - seq >= 2 &&
	      wv.reply.sequence - seq <= 3 && waited > 15000000 && waited < 60000000);
	seq = wv.reply.sequence;
	wv = (union drm_wait_vblank){ .request = { .type = _DRM_VBLANK_ABSOLUTE |
							   _DRM_VBLANK_NEXTONMISS,
						   .sequence = seq } };
	check("the next, if the one asked for has come",
	      ioctl(fd, DRM_IOCTL_WAIT_VBLANK, &wv) == 0 && wv.reply.sequence > seq);
	wv = (union drm_wait_vblank){ .request = { .type = _DRM_VBLANK_RELATIVE | 1 <<
						   _DRM_VBLANK_HIGH_CRTC_SHIFT } };
	check("and none of a CRTC there is not", ioctl(fd, DRM_IOCTL_WAIT_VBLANK, &wv) < 0 &&
	      errno == EINVAL);

	/* An event at the next. */
	wv = (union drm_wait_vblank){ .request = { .type = _DRM_VBLANK_RELATIVE | _DRM_VBLANK_EVENT,
						   .sequence = 1, .signal = 0x99 } };
	ok = ioctl(fd, DRM_IOCTL_WAIT_VBLANK, &wv) == 0;
	seq = wv.reply.sequence;
	check("an event at a blank", ok && next_event(fd, &e1, sizeof(e1)) &&
	      e1.base.type == DRM_EVENT_VBLANK && e1.user_data == 0x99 && e1.sequence == seq &&
	      e1.crtc_id == crtc);

	/* The 64-bit count, and an event at one of it. */
	struct drm_crtc_get_sequence gs = { .crtc_id = crtc };
	ok = ioctl(fd, DRM_IOCTL_CRTC_GET_SEQUENCE, &gs) == 0;
	check("CRTC_GET_SEQUENCE: on, and where", ok && gs.active && (uint32_t)gs.sequence >= seq);
	struct drm_crtc_queue_sequence qs = { .crtc_id = crtc, .flags = DRM_CRTC_SEQUENCE_RELATIVE,
					      .sequence = 1, .user_data = 0x77 };
	struct drm_event_crtc_sequence es;
	ok = ioctl(fd, DRM_IOCTL_CRTC_QUEUE_SEQUENCE, &qs) == 0;
	check("CRTC_QUEUE_SEQUENCE: an event then", ok && qs.sequence > gs.sequence &&
	      next_event(fd, &es, sizeof(es)) && es.base.type == DRM_EVENT_CRTC_SEQUENCE &&
	      es.user_data == 0x77 && es.sequence == qs.sequence);
}

/* The cursor: its size, plane, and a buffer shown, moved and hidden. */
static void cursor(int fd, uint32_t crtc)
{
	struct drm_get_cap cw = { .capability = DRM_CAP_CURSOR_WIDTH };
	struct drm_get_cap ch = { .capability = DRM_CAP_CURSOR_HEIGHT };
	check("a cursor, 64 by 64", ioctl(fd, DRM_IOCTL_GET_CAP, &cw) == 0 && cw.value == 64 &&
	      ioctl(fd, DRM_IOCTL_GET_CAP, &ch) == 0 && ch.value == 64);

	/* Its plane, listed only to who takes universal planes. */
	uint32_t planes[4];
	struct drm_mode_get_plane_res pr = { .plane_id_ptr = (uintptr_t)planes, .count_planes = 4 };
	bool ok = ioctl(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pr) == 0 && pr.count_planes == 0;
	struct drm_set_client_cap cc = { DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1 };
	pr.count_planes = 4;
	ok = ok && ioctl(fd, DRM_IOCTL_SET_CLIENT_CAP, &cc) == 0 &&
	     ioctl(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pr) == 0 && pr.count_planes == 2;
	struct drm_mode_get_plane gp = { .plane_id = ok ? planes[1] : 0 };
	uint32_t format = 0;
	gp.format_type_ptr = (uintptr_t)&format;
	gp.count_format_types = 1;
	check("a plane for it", ok && ioctl(fd, DRM_IOCTL_MODE_GETPLANE, &gp) == 0 &&
	      gp.crtc_id == 0 && gp.count_format_types == 1 && format == DRM_FORMAT_ARGB8888);

	/* A white arrowhead on clear, its hotspot just in it. */
	struct drm_mode_create_dumb cd = { .width = 64, .height = 64, .bpp = 32 };
	ok = ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &cd) == 0;
	uint32_t *p = ok ? map_dumb(fd, cd.handle, cd.size) : NULL;
	if (p) {
		memset(p, 0, cd.size);
		for (uint32_t y = 0; y < 16; y++)
			for (uint32_t x = 0; x <= y; x++)
				p[y * (cd.pitch / 4) + x] = 0xffffffff;
	}
	struct drm_mode_cursor2 c2 = { .flags = DRM_MODE_CURSOR_BO, .crtc_id = crtc,
				       .width = 64, .height = 64, .handle = cd.handle,
				       .hot_x = 1, .hot_y = 2 };
	check("shown", p && ioctl(fd, DRM_IOCTL_MODE_CURSOR2, &c2) == 0);
	gp.count_format_types = 0;
	check("on its plane", ioctl(fd, DRM_IOCTL_MODE_GETPLANE, &gp) == 0 && gp.crtc_id == crtc);
	struct drm_mode_cursor c = { .flags = DRM_MODE_CURSOR_MOVE, .crtc_id = crtc,
				     .x = 512, .y = 384 };
	check("moved", ioctl(fd, DRM_IOCTL_MODE_CURSOR, &c) == 0);
	c.x = -8;
	check("partly off the screen", ioctl(fd, DRM_IOCTL_MODE_CURSOR, &c) == 0);
	c = (struct drm_mode_cursor){ .flags = DRM_MODE_CURSOR_BO, .crtc_id = crtc, .width = 65,
				      .height = 64, .handle = cd.handle };
	check("no bigger than it may be", ioctl(fd, DRM_IOCTL_MODE_CURSOR, &c) < 0 &&
	      errno == EINVAL);
	int other = open(CARD, O_RDWR | O_CLOEXEC);
	c.width = 64;
	check("and only the master's", other >= 0 && ioctl(other, DRM_IOCTL_MODE_CURSOR, &c) < 0 &&
	      errno == EACCES);
	close(other);
	struct drm_gem_close gcl = { .handle = cd.handle };
	check("its handle gone, still shown", ioctl(fd, DRM_IOCTL_GEM_CLOSE, &gcl) == 0 &&
	      ioctl(fd, DRM_IOCTL_MODE_CURSOR, &c) < 0 && errno == ENOENT &&
	      ioctl(fd, DRM_IOCTL_MODE_GETPLANE, &gp) == 0 && gp.crtc_id == crtc);
	c.handle = 0;
	check("hidden", ioctl(fd, DRM_IOCTL_MODE_CURSOR, &c) == 0 &&
	      ioctl(fd, DRM_IOCTL_MODE_GETPLANE, &gp) == 0 && gp.crtc_id == 0);
	if (p)
		munmap(p, cd.size);
}

static int prime(void)
{
	int fd = open(CARD, O_RDWR | O_CLOEXEC);
	struct drm_get_cap cap = { .capability = DRM_CAP_PRIME };
	check("the card shares buffers (PRIME), both ways", fd >= 0 &&
	      ioctl(fd, DRM_IOCTL_GET_CAP, &cap) == 0 &&
	      cap.value == (DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT));
	struct drm_mode_create_dumb c = { .width = 256, .height = 256, .bpp = 32 };
	uint32_t *a = NULL;
	if (fd >= 0 && ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &c) == 0)
		a = map_dumb(fd, c.handle, c.size);
	check("a buffer, mapped", a != NULL);
	if (!a)
		return done();
	for (uint32_t i = 0; i < c.size / 4; i++)
		a[i] = i * 2654435761u;

	/* The buffer as a file. */
	int buf = export(fd, c.handle, DRM_CLOEXEC | DRM_RDWR);
	check("it as a dma-buf, close-on-exec", buf >= 0 && (fcntl(buf, F_GETFD) & FD_CLOEXEC));
	check("whose size lseek finds", lseek(buf, 0, SEEK_END) == (off_t)c.size &&
	      lseek(buf, 0, SEEK_SET) == 0);
	uint32_t *b = mmap(NULL, c.size, PROT_READ | PROT_WRITE, MAP_SHARED, buf, 0);
	struct dma_buf_sync sync = { DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW };
	bool ok = b != MAP_FAILED && ioctl(buf, DMA_BUF_IOCTL_SYNC, &sync) == 0;
	for (uint32_t i = 0; ok && i < c.size / 4; i++)
		ok = b[i] == i * 2654435761u;
	if (ok)
		b[7] = 0x12345678;
	sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW;
	check("mapped, the same memory", ok && a[7] == 0x12345678 &&
	      ioctl(buf, DMA_BUF_IOCTL_SYNC, &sync) == 0);

	/* Another client takes it: one handle for it, however often. */
	int other = open(CARD, O_RDWR | O_CLOEXEC);
	uint32_t h = import(other, buf);
	uint32_t *o = h ? map_dumb(other, h, c.size) : NULL;
	check("another client takes it", o && o[7] == 0x12345678 && o[8] == a[8]);
	check("with one handle, however often", h && import(other, buf) == h);
	check("and not a file that is no buffer's", !import(other, fd) && errno == EBADF &&
	      !import(other, 0) && errno == EBADF);
	check("nor a handle of none", export(fd, 9999, 0) < 0 && errno == ENOENT);

	/* So does one in another process, given the file. */
	pid_t pid = fork();
	if (pid == 0) {
		int mine = open(CARD, O_RDWR | O_CLOEXEC);
		uint32_t hc = import(mine, buf);
		uint32_t *m = hc ? map_dumb(mine, hc, c.size) : NULL;
		if (m)
			m[9] = 0xcafe;
		_exit(m && m[7] == 0x12345678 ? 0 : 1);
	}
	int status;
	check("so does another process, given the file", pid > 0 &&
	      waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
	      WEXITSTATUS(status) == 0 && a[9] == 0xcafe);

	/* It lasts while anyone has it. */
	struct drm_gem_close gc = { .handle = c.handle };
	munmap(a, c.size);
	munmap(b, c.size);
	close(buf);
	check("it lasts while a client has it", ioctl(fd, DRM_IOCTL_GEM_CLOSE, &gc) == 0 &&
	      o[7] == 0x12345678 && o[9] == 0xcafe);
	gc.handle = h;
	check("until the last lets go", ioctl(other, DRM_IOCTL_GEM_CLOSE, &gc) == 0 &&
	      ioctl(other, DRM_IOCTL_GEM_CLOSE, &gc) < 0);
	close(other);
	close(fd);
	return done();
}

/* virgl's commands, as Mesa's virgl driver encodes them (virglrenderer's virgl_protocol.h). */
#define VIRGL_CMD(op, obj, len)         ((op) | (obj) << 8 | (len) << 16)
#define VIRGL_CCMD_CREATE_OBJECT        1
#define VIRGL_CCMD_SET_FRAMEBUFFER_STATE 5
#define VIRGL_CCMD_CLEAR                7
#define VIRGL_OBJECT_SURFACE            8
#define VIRGL_FORMAT_B8G8R8X8_UNORM     2
#define VIRGL_FORMAT_R8_UNORM           64
#define VIRGL_BIND_RENDER_TARGET        (1 << 1)
#define VIRGL_BIND_SAMPLER_VIEW         (1 << 3)
#define VIRGL_BIND_VERTEX_BUFFER        (1 << 4)
#define PIPE_BUFFER                     0
#define PIPE_TEXTURE_2D                 2
#define PIPE_CLEAR_COLOR0               (1 << 2)

static uint32_t float_bits(float f)
{
	uint32_t u;
	memcpy(&u, &f, sizeof(u));
	return u;
}

/* A 3D resource of the host's (and a buffer of ours, its backing), mapped. */
static bool make_resource(int fd, struct drm_virtgpu_resource_create *rc, void **p)
{
	if (ioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, rc) < 0 || !rc->bo_handle)
		return false;
	struct drm_virtgpu_map m = { .handle = rc->bo_handle };
	if (ioctl(fd, DRM_IOCTL_VIRTGPU_MAP, &m) < 0)
		return false;
	*p = mmap(NULL, rc->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, m.offset);
	return *p != MAP_FAILED;
}

static int virgl(void)
{
	/* The render node: buffers and 3D, not modes. */
	struct stat st;
	int rfd = open(RENDER, O_RDWR | O_CLOEXEC);
	check("open " RENDER, rfd >= 0 && fstat(rfd, &st) == 0 &&
	      major(st.st_rdev) == 226 && minor(st.st_rdev) == 128);
	if (rfd < 0)
		return done();
	struct drm_mode_card_res res = { 0 };
	check("it may not ask for modes", ioctl(rfd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0 &&
	      errno == EACCES);

	int has3d = 0, capsets = 0;
	struct drm_virtgpu_getparam gp = { VIRTGPU_PARAM_3D_FEATURES, (uintptr_t)&has3d };
	struct drm_virtgpu_getparam gc = { VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs,
					   (uintptr_t)&capsets };
	check("the host does 3D, with virgl's capability sets",
	      ioctl(rfd, DRM_IOCTL_VIRTGPU_GETPARAM, &gp) == 0 && has3d == 1 &&
	      ioctl(rfd, DRM_IOCTL_VIRTGPU_GETPARAM, &gc) == 0 &&
	      (capsets & (1 << VIRTGPU_DRM_CAPSET_VIRGL)));
	if (has3d != 1)
		return done();
	uint32_t caps[64] = { 0 };
	struct drm_virtgpu_get_caps g = { .cap_set_id = VIRTGPU_DRM_CAPSET_VIRGL,
					  .addr = (uintptr_t)caps, .size = sizeof(caps) };
	check("virgl's capability set (its version first)",
	      ioctl(rfd, DRM_IOCTL_VIRTGPU_GET_CAPS, &g) == 0 && caps[0] >= 1);

	/* A buffer, to the host and back. */
	struct drm_virtgpu_resource_create rb = {
		.target = PIPE_BUFFER, .format = VIRGL_FORMAT_R8_UNORM,
		.bind = VIRGL_BIND_VERTEX_BUFFER, .width = 4096, .height = 1, .depth = 1,
		.array_size = 1, .size = 4096 };
	uint8_t *buf;
	bool ok = make_resource(rfd, &rb, (void **)&buf);
	check("a buffer, mapped", ok);
	if (!ok)
		return done();
	for (int i = 0; i < 4096; i++)
		buf[i] = i * 7;
	struct drm_virtgpu_3d_transfer_to_host to = { .bo_handle = rb.bo_handle,
						      .box = { 0, 0, 0, 4096, 1, 1 } };
	struct drm_virtgpu_3d_transfer_from_host from = { .bo_handle = rb.bo_handle,
							  .box = { 0, 0, 0, 4096, 1, 1 } };
	struct drm_virtgpu_3d_wait w = { .handle = rb.bo_handle };
	ok = ioctl(rfd, DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST, &to) == 0;
	memset(buf, 0, 4096);
	ok = ok && ioctl(rfd, DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST, &from) == 0 &&
	     ioctl(rfd, DRM_IOCTL_VIRTGPU_WAIT, &w) == 0;
	for (int i = 0; ok && i < 4096; i++)
		ok = buf[i] == (uint8_t)(i * 7);
	check("it goes to the host and comes back", ok);
	struct drm_gem_close gcl = { .handle = rb.bo_handle };
	check("and goes", ioctl(rfd, DRM_IOCTL_GEM_CLOSE, &gcl) == 0);

	/* A texture the host clears to magenta, which the card takes (PRIME) and shows. */
	int fd = open(CARD, O_RDWR | O_CLOEXEC);
	uint32_t crtc = 0, conn = 0;
	res = (struct drm_mode_card_res){ .crtc_id_ptr = (uintptr_t)&crtc, .count_crtcs = 1,
					  .connector_id_ptr = (uintptr_t)&conn,
					  .count_connectors = 1 };
	struct drm_mode_modeinfo mode;
	struct drm_mode_get_connector gco = { .modes_ptr = (uintptr_t)&mode, .count_modes = 1 };
	ok = fd >= 0 && ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) == 0 &&
	     (gco.connector_id = conn) && ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &gco) == 0;
	check("the card, its CRTC and mode", ok);
	if (!ok)
		return done();
	uint32_t width = mode.hdisplay, height = mode.vdisplay, pitch = width * 4;
	struct drm_virtgpu_resource_create rt = {
		.target = PIPE_TEXTURE_2D, .format = VIRGL_FORMAT_B8G8R8X8_UNORM,
		.bind = VIRGL_BIND_RENDER_TARGET | VIRGL_BIND_SAMPLER_VIEW, .width = width,
		.height = height, .depth = 1, .array_size = 1, .size = pitch * height,
		.stride = pitch };
	uint32_t *pixels;
	ok = make_resource(rfd, &rt, (void **)&pixels);
	check("a texture, mapped", ok);
	if (!ok)
		return done();
	uint32_t cmds[] = {
		VIRGL_CMD(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_SURFACE, 5),
		1, rt.res_handle, VIRGL_FORMAT_B8G8R8X8_UNORM, 0, 0,
		VIRGL_CMD(VIRGL_CCMD_SET_FRAMEBUFFER_STATE, 0, 3), 1, 0, 1,
		VIRGL_CMD(VIRGL_CCMD_CLEAR, 0, 8), PIPE_CLEAR_COLOR0,
		float_bits(1), float_bits(0), float_bits(1), float_bits(1), 0, 0, 0,
	};
	struct drm_virtgpu_execbuffer eb = { .size = sizeof(cmds), .command = (uintptr_t)cmds,
					     .bo_handles = (uintptr_t)&rt.bo_handle,
					     .num_bo_handles = 1 };
	check("the host clears it", ioctl(rfd, DRM_IOCTL_VIRTGPU_EXECBUFFER, &eb) == 0);
	struct drm_virtgpu_3d_transfer_from_host tf = { .bo_handle = rt.bo_handle,
							.box = { 0, 0, 0, width, height, 1 },
							.stride = pitch };
	check("to magenta, which we read back",
	      ioctl(rfd, DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST, &tf) == 0 &&
	      (pixels[0] & 0xffffff) == 0xff00ff &&
	      (pixels[(height - 1) * width + width - 1] & 0xffffff) == 0xff00ff);
	int dmabuf = export(rfd, rt.bo_handle, DRM_CLOEXEC);
	uint32_t shown = dmabuf >= 0 ? import(fd, dmabuf) : 0;
	check("the card takes it", shown != 0);
	close(dmabuf);
	struct drm_mode_fb_cmd2 f = { .width = width, .height = height,
				      .pixel_format = DRM_FORMAT_XRGB8888,
				      .handles = { shown }, .pitches = { pitch } };
	struct drm_mode_crtc sc = { .crtc_id = crtc, .mode_valid = 1, .mode = mode,
				    .set_connectors_ptr = (uintptr_t)&conn, .count_connectors = 1 };
	check("shown", ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &f) == 0 && (sc.fb_id = f.fb_id) &&
	      ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &sc) == 0);

	unlink(PIDFILE);
	pid_t pid = fork();
	if (pid == 0)
		hold();
	for (int i = 0; i < 100 && access(PIDFILE, F_OK) < 0; i++)
		usleep(20000);
	check("a child keeps the picture", pid > 0 && access(PIDFILE, F_OK) == 0);
	return done();
}

int main(int argc, char **argv)
{
	if (argc > 1 && strcmp(argv[1], "stop") == 0)
		return stop();
	if (argc > 1 && strcmp(argv[1], "virgl") == 0)
		return virgl();
	if (argc > 1 && strcmp(argv[1], "prime") == 0)
		return prime();
	if (argc > 1 && strcmp(argv[1], "size") == 0) {
		struct winsize ws;
		if (ioctl(0, TIOCGWINSZ, &ws) < 0)
			return 1;
		printf("drmtest: %d columns, %d rows\n", ws.ws_col, ws.ws_row);
		return 0;
	}

	int fd = open(CARD, O_RDWR | O_CLOEXEC);
	check("open " CARD, fd >= 0);
	if (fd < 0)
		return done();

	char name[32] = "";
	struct drm_version v = { .name_len = sizeof(name) - 1, .name = name };
	check("the driver is virtio_gpu", ioctl(fd, DRM_IOCTL_VERSION, &v) == 0 &&
	      strcmp(name, "virtio_gpu") == 0 && v.name_len == 10);
	struct drm_get_cap cap = { .capability = DRM_CAP_DUMB_BUFFER };
	check("it has dumb buffers", ioctl(fd, DRM_IOCTL_GET_CAP, &cap) == 0 && cap.value == 1);

	/* How many, then which (as libdrm asks). */
	struct drm_mode_card_res res = { 0 };
	uint32_t crtc = 0, conn = 0, enc = 0;
	bool ok = ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) == 0 && res.count_crtcs >= 1 &&
		  res.count_connectors >= 1 && res.count_encoders >= 1 && res.count_fbs == 0;
	if (ok) {
		res = (struct drm_mode_card_res){
			.crtc_id_ptr = (uintptr_t)&crtc, .count_crtcs = 1,
			.connector_id_ptr = (uintptr_t)&conn, .count_connectors = 1,
			.encoder_id_ptr = (uintptr_t)&enc, .count_encoders = 1,
		};
		ok = ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) == 0 && crtc && conn && enc;
	}
	check("its resources: a CRTC, an encoder and a connector", ok);

	struct drm_mode_modeinfo modes[16];
	struct drm_mode_get_connector gc = { .connector_id = conn };
	ok = ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &gc) == 0 && gc.connection == 1 &&
	     gc.count_modes >= 1 && gc.count_modes <= 16;
	if (ok) {
		gc.modes_ptr = (uintptr_t)modes;
		gc.count_encoders = gc.count_props = 0;
		ok = ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &gc) == 0;
	}
	check("the connector is connected, with modes", ok);
	struct drm_mode_modeinfo *mode = &modes[0];
	printf("drmtest: %s, %u modes\n", ok ? mode->name : "?", ok ? gc.count_modes : 0);
	check("its preferred mode is the window's size", ok &&
	      (mode->type & DRM_MODE_TYPE_PREFERRED) && mode->hdisplay == 1024 &&
	      mode->vdisplay == 768);
	if (!ok)
		return done();
	uint32_t w = mode->hdisplay, h = mode->vdisplay;

	struct buffer a, b;
	ok = make_buffer(fd, w, h, &a) && make_buffer(fd, w, h, &b);
	check("two buffers, mapped, and framebuffers of them", ok);
	if (!ok)
		return done();
	fill(&b, 0, 0, w, h, 0xffff00);
	fill(&a, 0, 0, w / 2, h / 2, 0xff0000);
	fill(&a, w / 2, 0, w - w / 2, h / 2, 0x00ff00);
	fill(&a, 0, h / 2, w / 2, h - h / 2, 0x0000ff);
	fill(&a, w / 2, h / 2, w - w / 2, h - h / 2, 0xffffff);
	check("what is drawn reads back", a.pixels[0] == 0xff0000 &&
	      a.pixels[(h - 1) * (a.pitch / 4) + w - 1] == 0xffffff);

	/* Another open is not the master. */
	int other = open(CARD, O_RDWR | O_CLOEXEC);
	struct drm_mode_crtc sc = { .crtc_id = crtc, .fb_id = b.fb, .mode_valid = 1, .mode = *mode,
				    .set_connectors_ptr = (uintptr_t)&conn, .count_connectors = 1 };
	check("another open may not set modes", other >= 0 &&
	      ioctl(other, DRM_IOCTL_MODE_SETCRTC, &sc) < 0 && errno == EACCES);
	close(other);

	check("show B", ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &sc) == 0);
	struct drm_mode_crtc gcr = { .crtc_id = crtc };
	check("the CRTC shows it", ioctl(fd, DRM_IOCTL_MODE_GETCRTC, &gcr) == 0 &&
	      gcr.fb_id == b.fb && gcr.mode_valid && gcr.mode.hdisplay == w);

	struct drm_mode_crtc_page_flip pf = { .crtc_id = crtc, .fb_id = a.fb,
					      .flags = DRM_MODE_PAGE_FLIP_EVENT,
					      .user_data = 0x1234 };
	check("flip to A", ioctl(fd, DRM_IOCTL_MODE_PAGE_FLIP, &pf) == 0);
	struct pollfd pfd = { fd, POLLIN, 0 };
	struct drm_event_vblank ev;
	check("its event comes", poll(&pfd, 1, 5000) == 1 && read(fd, &ev, sizeof(ev)) ==
	      sizeof(ev) && ev.base.type == DRM_EVENT_FLIP_COMPLETE && ev.user_data == 0x1234 &&
	      ev.crtc_id == crtc);
	check("and no more", poll(&pfd, 1, 0) == 0);
	vblanks(fd, crtc, a.fb, b.fb);
	cursor(fd, crtc);

	/* A square said to have changed, and one not. */
	fill(&a, 100, 100, 32, 32, 0xff00ff);
	struct drm_clip_rect clip = { 100, 100, 132, 132 };
	struct drm_mode_fb_dirty_cmd dc = { .fb_id = a.fb, .clips_ptr = (uintptr_t)&clip,
					    .num_clips = 1 };
	check("say what changed", ioctl(fd, DRM_IOCTL_MODE_DIRTYFB, &dc) == 0);
	fill(&a, 300, 100, 32, 32, 0x00ffff);

	/* The picture stays while the child has the card open. */
	unlink(PIDFILE);
	pid_t pid = fork();
	if (pid == 0)
		hold();
	for (int i = 0; i < 100 && access(PIDFILE, F_OK) < 0; i++)
		usleep(20000);
	check("a child keeps the picture", pid > 0 && access(PIDFILE, F_OK) == 0);
	return done();
}
