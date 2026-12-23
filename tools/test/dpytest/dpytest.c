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
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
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

/* Pixels of the screen that are 'color'. */
static long count(uint32_t color)
{
	int h = sys_handle_dup(shot_obj, 0);   /* (sent, and so ours no longer) */
	struct ipc_msg m = { .tag = DPY_SCREENSHOT | IPC_TAG_HANDLE, .w = { 0, 0, 0, h } };
	long r = ipc_rpc(service, &m);
	sys_handle_close(h);
	if (r < 0)
		return -1;
	long n = 0;
	for (long i = 0; i < (long)screen_w * screen_h; i++)
		n += (shot[i] & 0xffffff) == color;
	return n;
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
	check("blended", count(blend) == 50 * 40 && count(GREEN) == 200 * 100 - 50 * 40);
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
	char typed[64] = "";
	while (next_event(&c, &e, 20000)) {
		if (e.type == DPY_EV_FRAME)
			frame = true;
		else if (e.type == DPY_EV_ENTER)
			enter = true;
		else if (e.type == DPY_EV_BUTTON && e.a == BTN_LEFT)
			*(e.b ? &down : &up) = true;
		else if (e.type == DPY_EV_KEY && e.b && e.text[0])
			strncat(typed, e.text, sizeof(typed) - strlen(typed) - 1);
		if (strchr(typed, '!'))
			break;
	}
	printf("frame %d enter %d down %d up %d typed %s\n", frame, enter, down, up, typed);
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
	death();
	printf("dpytest: %d failed\n", failures);
	return failures != 0;
}
