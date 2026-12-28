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
 * Then a child keeps the card open, and so the picture shown, until
 * "drmtest stop" (or a minute).  Prints "drmtest: N failed".
 *
 *   drmtest            the checks; the picture stays
 *   drmtest stop       take it away
 *   drmtest size       the size of the terminal it runs on (the
 *                      console's, which follows the display's)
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
#include <unistd.h>
#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>

#define CARD    "/dev/dri/card0"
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

int main(int argc, char **argv)
{
	if (argc > 1 && strcmp(argv[1], "stop") == 0)
		return stop();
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
