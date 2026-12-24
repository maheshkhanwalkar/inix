/*
 * dpytest: the display server (<inix/display.h>).
 *
 * As root, with no arguments: windows are shown and replaced (the
 * screen is looked at with DPY_SCREENSHOT), buffers come back, popups
 * are blended over their parents, a client that breaks the protocol is
 * cut off, and the windows of one that dies go.
 *
 * "dpytest input": a window waits for the pointer, a click and a key,
 * which the test sends through QEMU's monitor while the display is on
 * the screen (Ctrl-Alt-F5), and says what came.
 */
#define _GNU_SOURCE             /* (memfd_create) */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <inix/display.h>
#include <inix/input.h>
#include <inix/ipc.h>
#include <inix/server.h>
#include <inix/spawn.h>
#include <inix/sys.h>

static int failures;
static int service;             /* the display's service handle */
static int screen_w, screen_h;

static void check(const char *what, bool ok)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	failures += !ok;
}

/* ------------------------------------------------------------ the client */

struct conn {
	int h, fd;
	uint32_t batch[1024];
	size_t n;               /* words in batch */
};

static bool dpy_connect(struct conn *c)
{
	struct ipc_msg m = { .tag = DPY_OPEN };
	if (ipc_rpc(service, &m) < 0 || !(m.tag & IPC_TAG_HANDLE))
		return false;
	c->h = m.w[3];
	c->fd = handle_open(c->h, O_RDWR);
	c->n = 0;
	return c->fd >= 0;
}

/* Add a command: op, the surface, then the words in a[]. */
static void cmd(struct conn *c, int op, uint32_t id, int n, const uint32_t *a)
{
	struct dpy_cmd h = { op, sizeof(h) + 4 * n, id };
	memcpy(&c->batch[c->n], &h, sizeof(h));
	memcpy(&c->batch[c->n + 2], a, 4 * n);
	c->n += 2 + n;
}

static long flush(struct conn *c)
{
	struct ipc_msg m = { .tag = DPY_BATCH, .sbuf = c->batch, .slen = c->n * 4 };
	c->n = 0;
	return ipc_rpc(c->h, &m);
}

struct buf {
	uint32_t id;
	uint32_t *px;
	int w, h;
};

/* A buffer of w x h pixels, all 'color'. */
static bool buffer(struct conn *c, struct buf *b, uint32_t id, int w, int h, int format,
		   uint32_t color)
{
	size_t size = ((size_t)w * h * 4 + 4095) & ~4095ul;
	int obj = sys_memobj_create(size);
	if (obj < 0)
		return false;
	b->px = (uint32_t *)sys_vm_map_obj(obj, 0, size, PROT_READ | PROT_WRITE);
	b->id = id;
	b->w = w;
	b->h = h;
	for (int i = 0; i < w * h; i++)
		b->px[i] = color;
	struct ipc_msg m = { .tag = DPY_BUFFER | IPC_TAG_HANDLE,
			     .w = { id, w | (uint64_t)h << 32, w * 4 | (uint64_t)format << 32, obj } };
	long r = ipc_rpc(c->h, &m);
	sys_handle_close(obj);
	return r == 0;
}

/* Show b on surface s, all of it changed. */
static long show(struct conn *c, uint32_t s, const struct buf *b, bool frame)
{
	cmd(c, DPY_ATTACH, s, 1, (uint32_t[]){ b ? b->id : 0 });
	if (b)
		cmd(c, DPY_DAMAGE, s, 4, (uint32_t[]){ 0, 0, b->w, b->h });
	if (frame)
		cmd(c, DPY_FRAME, s, 0, NULL);
	cmd(c, DPY_COMMIT, s, 0, NULL);
	return flush(c);
}

/* The next event, waiting at most ms; false if none came. */
static bool next_event(struct conn *c, struct dpy_event *e, int ms)
{
	struct epoll_event ev = { .events = EPOLLIN };
	int ep = epoll_create1(0);
	bool ok = ep >= 0 && epoll_ctl(ep, EPOLL_CTL_ADD, c->fd, &ev) == 0 &&
		  epoll_wait(ep, &ev, 1, ms) == 1 && read(c->fd, e, sizeof(*e)) == sizeof(*e);
	if (ep >= 0)
		close(ep);
	return ok;
}

/* Wait for an event of a type (others are passed over). */
static bool wait_for(struct conn *c, int type, struct dpy_event *e, int ms)
{
	while (next_event(c, e, ms))
		if (e->type == type)
			return true;
	return false;
}

/* A toplevel window, configured: true when the display has answered. */
static bool toplevel(struct conn *c, uint32_t id, const char *title)
{
	struct dpy_event e;
	uint32_t t[16] = { 0 };
	strncpy((char *)t, title, sizeof(t) - 1);
	cmd(c, DPY_SURFACE, id, 4, (uint32_t[]){ DPY_TOPLEVEL, 0, 0, 0 });
	cmd(c, DPY_TITLE, id, (strlen(title) + 3) / 4, t);
	if (flush(c) < 0 || !wait_for(c, DPY_EV_CONFIGURE, &e, 2000))
		return false;
	cmd(c, DPY_ACK_CONFIGURE, id, 1, (uint32_t[]){ e.x });
	return e.id == id && e.a == 0 && e.b == 0;
}

/* --------------------------------------------------------------- screen */

static uint32_t *shot;
static int shot_obj;

/* Pixels of the screen that are 'color' (with the pointer, or not). */
static long count_shot(uint32_t color, unsigned flags)
{
	int h = sys_handle_dup(shot_obj, 0);   /* (sent, and so ours no longer) */
	struct ipc_msg m = { .tag = DPY_SCREENSHOT | IPC_TAG_HANDLE, .w = { flags, 0, 0, h } };
	long r = ipc_rpc(service, &m);
	sys_handle_close(h);
	if (r < 0)
		return -1;
	long n = 0;
	for (long i = 0; i < (long)screen_w * screen_h; i++)
		n += (shot[i] & 0xffffff) == color;
	return n;
}

static long count(uint32_t color)
{
	return count_shot(color, 0);
}

/* Where the screen is 'color' in the last screenshot (count() takes one): its bounds. */
static bool find(uint32_t color, int *x, int *y, int *w, int *h)
{
	int x0 = screen_w, y0 = screen_h, x1 = -1, y1 = -1;
	for (int j = 0; j < screen_h; j++)
		for (int i = 0; i < screen_w; i++)
			if ((shot[(size_t)j * screen_w + i] & 0xffffff) == color) {
				x0 = i < x0 ? i : x0, x1 = i > x1 ? i : x1;
				y0 = j < y0 ? j : y0, y1 = j > y1 ? j : y1;
			}
	*x = x0, *y = y0, *w = x1 - x0 + 1, *h = y1 - y0 + 1;
	return x1 >= 0;
}

/* Answer the next CONFIGURE (passing over other events): its size and flags. */
static bool configured(struct conn *c, uint32_t id, struct dpy_event *e)
{
	if (!wait_for(c, DPY_EV_CONFIGURE, e, 2000) || e->id != id)
		return false;
	cmd(c, DPY_ACK_CONFIGURE, id, 1, (uint32_t[]){ e->x });
	return true;
}

/* ---------------------------------------------------------------- tests */

#define RED     0xc03020
#define GREEN   0x20c030
#define DEAD    0x123456

static void windows(void)
{
	struct conn c;
	struct buf a, b, p;
	struct dpy_event e;

	check("connects", dpy_connect(&c));
	check("makes buffers", buffer(&c, &a, 1, 200, 100, DPY_XRGB8888, RED) &&
			       buffer(&c, &b, 2, 200, 100, DPY_XRGB8888, GREEN));
	check("a toplevel is configured", toplevel(&c, 1, "dpytest"));
	check("shown", show(&c, 1, &a, false) == 0 && count(RED) == 200 * 100);
	check("gets the keyboard", wait_for(&c, DPY_EV_FOCUS, &e, 1000) && e.a == 1);
	check("another buffer takes its place",
	      show(&c, 1, &b, false) == 0 && count(GREEN) == 200 * 100 && count(RED) == 0);
	check("which gives the first back", wait_for(&c, DPY_EV_RELEASE, &e, 1000) && e.id == 1);

	/* A popup, half transparent blue, over the window. */
	check("a popup buffer", buffer(&c, &p, 3, 50, 40, DPY_ARGB8888, 0x80000080));
	cmd(&c, DPY_SURFACE, 2, 4, (uint32_t[]){ DPY_POPUP, 1, 10, 10 });
	check("a popup is shown over it", flush(&c) == 0 && show(&c, 2, &p, false) == 0);
	uint32_t k = 256 - 0x80;
	uint32_t blend = 0x80 + (((GREEN & 0xff00ff) * k >> 8) & 0xff00ff) +
			 (((GREEN & 0x00ff00) * k >> 8) & 0x00ff00);
	/* (Its shadow falls on the window too.) */
	check("blended", count(blend) == 50 * 40 && count(GREEN) > 0 &&
			 count(GREEN) < 200 * 100 - 50 * 40);
	cmd(&c, DPY_DESTROY, 1, 0, NULL);
	check("and goes with its parent",
	      flush(&c) == 0 && count(blend) == 0 && count(GREEN) == 0);
	check("which is told", wait_for(&c, DPY_EV_CLOSE, &e, 1000) && e.id == 2);

	/* A wrong command: that connection ends, not the others. */
	struct conn bad;
	check("a second connection", dpy_connect(&bad) && toplevel(&bad, 5, "bad"));
	cmd(&bad, DPY_ATTACH, 5, 1, (uint32_t[]){ 99 });
	check("is cut off for a wrong command", flush(&bad) == -EPROTO);
	check("and stays so", flush(&bad) == -EPROTO && read(bad.fd, &e, sizeof(e)) < 0);
	check("the first goes on", toplevel(&c, 7, "still") && show(&c, 7, &a, false) == 0 &&
				   count(RED) == 200 * 100);
	close(bad.fd);
	close(c.fd);
	check("closing takes its windows away", count(RED) == 0);
}

#define BLUE    0x2040c0
#define ORANGE  0xe08020
#define FRAME   0x3a4252        /* the display's border round the focused window */

/* Buffers in one memfd; subsurfaces; decorations; maximizing. */
static void more(void)
{
	struct conn c;
	struct buf r;
	struct dpy_event e;
	int x, y, w, h, sx, sy;
	check("connects again", dpy_connect(&c) && buffer(&c, &r, 1, 200, 100, DPY_XRGB8888, RED));

	/* Two buffers in a memfd, the second at an offset off a page boundary. */
	int fd = memfd_create("pool", 0);
	size_t a = 40 * 30 * 4, size = 2 * a;
	uint32_t *pool = ftruncate(fd, size) == 0 ?
			 mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
	check("a pool", pool != MAP_FAILED);
	for (size_t i = 0; i < 2 * a / 4; i++)
		pool[i] = i < a / 4 ? BLUE : ORANGE;
	bool made = true;
	for (int i = 0; i < 2; i++) {
		struct ipc_msg m = { .tag = DPY_BUFFER | IPC_TAG_HANDLE,
				     .w = { (2 + i) | (uint64_t)(i * a) << 32, 40 | 30ull << 32,
					    40 * 4 | (uint64_t)DPY_XRGB8888 << 32,
					    sys_handle_dup(fd_handle(fd), 0) } };
		made &= ipc_rpc(c.h, &m) == 0;
		sys_handle_close(m.w[3]);
	}
	check("buffers at offsets of it (one not on a page boundary)", made);
	struct buf blue = { 2, NULL, 40, 30 }, orange = { 3, NULL, 40, 30 };

	/* A window with a subsurface. */
	check("a window", toplevel(&c, 1, "parts") && show(&c, 1, &r, false) == 0);
	cmd(&c, DPY_SURFACE, 2, 4, (uint32_t[]){ DPY_SUBSURFACE, 1, 20, 10 });
	check("a synchronised subsurface waits for its parent",
	      flush(&c) == 0 && show(&c, 2, &blue, false) == 0 && count(BLUE) == 0);
	cmd(&c, DPY_COMMIT, 1, 0, NULL);
	check("and comes with it", flush(&c) == 0 && count(BLUE) == 40 * 30);
	check("at its place", find(RED, &x, &y, &w, &h) && find(BLUE, &sx, &sy, &w, &h) &&
			      sx - x == 20 && sy - y == 10);
	cmd(&c, DPY_SUB_POSITION, 2, 2, (uint32_t[]){ 100, 50 });
	cmd(&c, DPY_COMMIT, 1, 0, NULL);
	check("it moves with its parent's commit", flush(&c) == 0 && count(BLUE) == 40 * 30 &&
	      find(BLUE, &sx, &sy, &w, &h) && sx - x == 100 && sy - y == 50);
	cmd(&c, DPY_SUB_SYNC, 2, 1, (uint32_t[]){ 0 });
	check("not synchronised, it shows at once",
	      flush(&c) == 0 && show(&c, 2, &orange, false) == 0 && count(ORANGE) == 40 * 30 &&
	      count(BLUE) == 0);
	check("only while its parent is", show(&c, 1, NULL, false) == 0 && count(ORANGE) == 0 &&
					  show(&c, 1, &r, false) == 0 && count(ORANGE) == 40 * 30);
	cmd(&c, DPY_DESTROY, 2, 0, NULL);
	check("and goes", flush(&c) == 0 && count(ORANGE) == 0 && count(RED) == 200 * 100);

	/* Decorations: ours, or the display's. */
	check("framed by the display", count(FRAME) > 0);
	cmd(&c, DPY_DECORATION, 1, 1, (uint32_t[]){ DPY_DECO_CLIENT });
	check("asking to draw our own", flush(&c) == 0 && configured(&c, 1, &e) &&
					!(e.flags & DPY_CF_DECORATED));
	check("no frame", show(&c, 1, &r, false) == 0 && count(FRAME) == 0);
	cmd(&c, DPY_DECORATION, 1, 1, (uint32_t[]){ DPY_DECO_SERVER });
	check("framed again", flush(&c) == 0 && configured(&c, 1, &e) &&
			      (e.flags & DPY_CF_DECORATED) && show(&c, 1, &r, false) == 0 &&
			      count(FRAME) > 0);

	/* Maximized: the screen less the frame, and back. */
	find(RED, &x, &y, &w, &h);
	cmd(&c, DPY_SET_STATE, 1, 1, (uint32_t[]){ DPY_STATE_MAXIMIZED });
	check("maximized: the size of the screen, less the frame",
	      flush(&c) == 0 && configured(&c, 1, &e) && (e.flags & DPY_CF_MAXIMIZED) &&
	      (int)e.a == screen_w - 8 && (int)e.b == screen_h - 36);
	struct buf big;
	check("drawn so", buffer(&c, &big, 9, e.a, e.b, DPY_XRGB8888, GREEN) &&
			  show(&c, 1, &big, false) == 0 && count(GREEN) == (long)e.a * e.b);
	check("in its place", find(GREEN, &sx, &sy, &w, &h) && sx == 4 && sy == 32);
	cmd(&c, DPY_SET_STATE, 1, 1, (uint32_t[]){ 0 });
	bool ok = flush(&c) == 0 && configured(&c, 1, &e);
	ok = ok && show(&c, 1, &r, false) == 0;
	ok = ok && count(RED) >= 0 && find(RED, &sx, &sy, &w, &h);    /* (a new screenshot) */
	check("and back as it was", ok && !(e.flags & DPY_CF_MAXIMIZED) && e.a == 200 &&
				    e.b == 100 && sx == x && sy == y);
	close(c.fd);
	close(fd);
}

/* "dpytest child": a window, and exit without a word. */
static int child(void)
{
	struct conn c;
	struct buf a;
	if (!dpy_connect(&c) || !buffer(&c, &a, 1, 64, 64, DPY_XRGB8888, DEAD) ||
	    !toplevel(&c, 1, "child") || show(&c, 1, &a, false) < 0)
		return 1;
	return count(DEAD) == 64 * 64 ? 0 : 2;
}

static void death(void)
{
	int proc = spawnv("/tests/dpytest", (char *[]){ "dpytest", "child", NULL }, NULL);
	int status = proc < 0 ? -1 : proc_wait(proc);
	check("a client's window is shown", WIFEXITED(status) && WEXITSTATUS(status) == 0);
	bool gone = false;
	for (int i = 0; i < 20 && !gone; i++) {
		gone = count(DEAD) == 0;
		if (!gone)
			sys_sleep(50000000);
	}
	check("and goes when it dies", gone);
}

/* "dpytest input": what the pointer and the keyboard do to a window. */
static int input(void)
{
	struct conn c;
	struct buf a;
	struct dpy_event e;
	if (!dpy_connect(&c) || !buffer(&c, &a, 1, 1000, 600, DPY_XRGB8888, GREEN) ||
	    !toplevel(&c, 1, "input") || show(&c, 1, &a, true) < 0)
		return 1;
	printf("waiting\n");
	fflush(stdout);
	bool frame = false, enter = false, down = false, up = false;
	long cursor = -1;
	struct buf pic;
	buffer(&c, &pic, 2, 16, 16, DPY_ARGB8888, 0xffc020c0);
	cmd(&c, DPY_SURFACE, 2, 4, (uint32_t[]){ DPY_CURSOR, 0, 0, 0 });
	show(&c, 2, &pic, false);
	char typed[64] = "";
	while (next_event(&c, &e, 20000)) {
		if (e.type == DPY_EV_FRAME)
			frame = true;
		else if (e.type == DPY_EV_ENTER && !enter) {
			enter = true;   /* our own pointer, while it is over us */
			cmd(&c, DPY_SET_CURSOR, 2, 3, (uint32_t[]){ 0, 8, 8 });
			flush(&c);
			cursor = count_shot(0xc020c0, DPY_SHOT_POINTER);
		}
		else if (e.type == DPY_EV_BUTTON && e.a == BTN_LEFT)
			*(e.b ? &down : &up) = true;
		else if (e.type == DPY_EV_KEY && e.b && e.text[0])
			strncat(typed, e.text, sizeof(typed) - strlen(typed) - 1);
		if (strchr(typed, '!'))
			break;
	}
	printf("frame %d enter %d cursor %ld down %d up %d typed %s\n", frame, enter, cursor,
	       down, up, typed);
	return 0;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if ((service = ns_lookup("display", false)) < 0) {
		printf("dpytest: no display\n");
		return 1;
	}
	struct ipc_msg m = { .tag = DPY_INFO };
	if (ipc_rpc(service, &m) < 0)
		return 1;
	screen_w = m.w[1];
	screen_h = m.w[2];
	size_t size = ((size_t)screen_w * screen_h * 4 + 4095) & ~4095ul;
	shot_obj = sys_memobj_create(size);
	shot = (uint32_t *)sys_vm_map_obj(shot_obj, 0, size, PROT_READ);

	if (argc > 1 && strcmp(argv[1], "child") == 0)
		return child();
	if (argc > 1 && strcmp(argv[1], "input") == 0)
		return input();
	windows();
	more();
	death();
	printf("dpytest: %d failed\n", failures);
	return failures != 0;
}
