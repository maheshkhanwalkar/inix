/*
 * libgui (see <inix/gui.h>): the display protocol (<inix/display.h>) for
 * programs.
 *
 * Commands are gathered in a batch, sent once a turn of the loop (or
 * when it fills).  Each window has up to NBUF buffers, each a memory
 * object of its own: one being drawn, the others the display's until it
 * gives them back.  A frame starts from a copy of the last one, so only
 * what changed is drawn again; it is drawn when the display says the
 * last was shown (FRAME), or at once when the window is new or has been
 * given a size (CONFIGURE), whose answer goes with it.
 *
 * The clipboard: what was copied is kept here, and a paste of it is
 * written to the paster's pipe by a watch, a PIPE_BUF at a time, so
 * that the loop never waits on another program (or on itself, pasting
 * what it copied).  A paste is read the same way.
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include <inix/sys/queue.h>
#include <inix/gui.h>

#define NBUF            3
#define BATCH_WORDS     (IPC_MAX_BULK / 4)
#define MAX_WATCH       16
#define MAX_TIMERS      32
#define MAX_SENDS       4       /* pastes of what we copied, being written */
#define MAX_PASTES      4       /* our pastes, being read */
#define TEXT_TYPE       "text/plain;charset=utf-8"

struct gbuf {
	uint32_t id;                    /* 0: none */
	uint32_t *px;
	size_t size;
	int w, h;
	bool busy;                      /* the display's (until RELEASE) */
	bool opaque;                    /* XRGB */
};

struct gui_window {
	struct gui *g;
	uint32_t id;
	struct gui_window *parent;
	const struct gui_handlers *ops;
	void *arg;
	int w, h;                       /* the size it is drawn at */
	int min_w, min_h;
	bool configured;                /* the display has said a size */
	bool ack;                       /* ... which is to be answered */
	uint32_t serial;
	unsigned state;                 /* DPY_CF_* */
	bool frame_pending;             /* FRAME not yet come for the last commit */
	struct draw_rect damage;        /* to be drawn (w 0: nothing) */
	struct gbuf bufs[NBUF];
	struct gbuf *last;              /* committed last */
	bool opaque;                    /* buffers are XRGB: what is drawn hides all below */
	LIST_ENTRY(gui_window) link;
};

struct timer {
	int id;                         /* 0: free */
	uint64_t when, every;           /* sys_clock() times; every 0: once */
	bool on_second;                 /* (gui_every_second) */
	void (*fn)(void *arg);
	void *arg;
};

struct watch {
	int fd;                         /* -1: free */
	void (*fn)(int fd, unsigned ev, void *arg);
	void *arg;
};

/* Text going to a pipe, or coming from one. */
struct transfer {
	int fd;                         /* -1: a free slot */
	struct gui *g;
	char *data;
	size_t len, done, cap;          /* done: written (sends); cap: room (pastes) */
	void (*fn)(const char *text, size_t len, void *arg);    /* pastes: who wants it */
	void *arg;
};

struct gui {
	int h, fd, ep;
	bool dead, quit;
	int screen_w, screen_h;
	uint32_t next_id;
	uint32_t batch[BATCH_WORDS];
	size_t n;
	LIST_HEAD(, gui_window) windows;
	int ntop;                       /* toplevels */
	struct timer timers[MAX_TIMERS];
	int next_timer;
	struct watch watches[MAX_WATCH];
	char *copied;                   /* what we offer on the clipboard (NULL: nothing) */
	size_t copied_len;
	uint32_t offer;                 /* its name */
	struct transfer sends[MAX_SENDS], pastes[MAX_PASTES];
};

/* -------------------------------------------------------------- commands */

static void flush(struct gui *g)
{
	if (!g->n || g->dead)
		return;
	struct ipc_msg m = { .tag = DPY_BATCH, .sbuf = g->batch, .slen = g->n * 4 };
	g->n = 0;
	if (ipc_rpc(g->h, &m) < 0)
		g->dead = true;
}

static void cmd(struct gui *g, int op, uint32_t id, size_t n, const uint32_t *a)
{
	if (g->n + 2 + n > BATCH_WORDS)
		flush(g);
	struct dpy_cmd c = { op, (uint16_t)(sizeof(c) + 4 * n), id };
	memcpy(&g->batch[g->n], &c, sizeof(c));
	memcpy(&g->batch[g->n + 2], a, 4 * n);
	g->n += 2 + n;
}

#define CMD(g, op, id, ...) \
	cmd(g, op, id, sizeof((uint32_t[]){ __VA_ARGS__ }) / 4, (uint32_t[]){ __VA_ARGS__ })

static void cmd_string(struct gui *g, int op, uint32_t id, const char *s)
{
	uint32_t a[16] = { 0 };
	size_t len = strlen(s) < sizeof(a) - 1 ? strlen(s) : sizeof(a) - 1;
	memcpy(a, s, len);
	cmd(g, op, id, (len + 4) / 4, a);
}

/* -------------------------------------------------------------- buffers */

static void free_buf(struct gui *g, struct gbuf *b)
{
	if (!b->id)
		return;
	cmd(g, DPY_DESTROY_BUFFER, b->id, 0, NULL);
	sys_vm_free(b->px, b->size);
	*b = (struct gbuf){ 0 };
}

static bool new_buf(struct gui *g, struct gbuf *b, int w, int h, bool opaque)
{
	size_t size = ((size_t)w * h * 4 + 4095) & ~(size_t)4095;
	int obj = sys_memobj_create(size);
	if (obj < 0)
		return false;
	long va = sys_vm_map_obj(obj, 0, size, PROT_READ | PROT_WRITE);
	uint32_t id = ++g->next_id;
	struct ipc_msg m = { .tag = DPY_BUFFER | IPC_TAG_HANDLE,
			     .w = { id, (uint64_t)w | (uint64_t)h << 32,
				    (uint64_t)w * 4 |
				    (uint64_t)(opaque ? DPY_XRGB8888 : DPY_ARGB8888) << 32, obj } };
	if (va < 0 || ipc_rpc(g->h, &m) < 0) {
		if (va >= 0)
			sys_vm_free((void *)va, size);
		sys_handle_close(obj);
		return false;
	}
	sys_handle_close(obj);  /* (the mappings keep it) */
	*b = (struct gbuf){ id, (uint32_t *)va, size, w, h, false, opaque };
	return true;
}

/* A buffer to draw the next frame in, w x h; NULL if all are the display's. */
static struct gbuf *get_buf(struct gui_window *w)
{
	struct gbuf *free_one = NULL;
	for (int i = 0; i < NBUF; i++) {
		struct gbuf *b = &w->bufs[i];
		if (b->id && !b->busy && b->w == w->w && b->h == w->h && b->opaque == w->opaque)
			return b;
		if (!b->busy && !free_one)
			free_one = b;
	}
	if (!free_one)
		return NULL;
	if (free_one == w->last)
		w->last = NULL;
	free_buf(w->g, free_one);
	return new_buf(w->g, free_one, w->w, w->h, w->opaque) ? free_one : NULL;
}

/* ---------------------------------------------------------------- frames */

static struct draw_rect rect_or(struct draw_rect a, struct draw_rect b)
{
	if (a.w <= 0 || a.h <= 0)
		return b;
	if (b.w <= 0 || b.h <= 0)
		return a;
	int x0 = a.x < b.x ? a.x : b.x, y0 = a.y < b.y ? a.y : b.y;
	int x1 = a.x + a.w > b.x + b.w ? a.x + a.w : b.x + b.w;
	int y1 = a.y + a.h > b.y + b.h ? a.y + a.h : b.y + b.h;
	return (struct draw_rect){ x0, y0, x1 - x0, y1 - y0 };
}

/* Draw a frame and commit it, if one is wanted and may be. */
static void draw_frame(struct gui_window *w)
{
	struct gui *g = w->g;
	if (!w->configured || (!w->damage.w && !w->ack) || (w->frame_pending && !w->ack))
		return;
	struct gbuf *b = get_buf(w);
	if (!b)
		return;                 /* (again when one comes back) */
	struct draw_rect all = { 0, 0, w->w, w->h }, dmg = w->damage;
	if (b != w->last) {
		if (w->last && w->last->w == b->w && w->last->h == b->h)
			memcpy(b->px, w->last->px, (size_t)b->w * b->h * 4);
		else
			dmg = all;      /* nothing to start from */
	}
	if (w->ack)
		CMD(g, DPY_ACK_CONFIGURE, w->id, w->serial);
	if (dmg.w > 0 && dmg.h > 0 && w->ops && w->ops->draw) {
		struct pixmap pm = { b->px, b->w, b->h, b->w };
		struct draw d;
		draw_init(&d, &pm);
		draw_clip(&d, dmg);
		w->ops->draw(w, &d, w->arg);
	}
	CMD(g, DPY_ATTACH, w->id, b->id);
	CMD(g, DPY_DAMAGE, w->id, dmg.x, dmg.y, dmg.w, dmg.h);
	CMD(g, DPY_FRAME, w->id);
	CMD(g, DPY_COMMIT, w->id);
	b->busy = true;
	w->last = b;
	w->frame_pending = true;
	w->ack = false;
	w->damage = (struct draw_rect){ 0 };
}

void gui_damage(struct gui_window *w, struct draw_rect r)
{
	struct draw_rect all = { 0, 0, w->w, w->h };
	int x0 = r.x > 0 ? r.x : 0, y0 = r.y > 0 ? r.y : 0;
	int x1 = r.x + r.w < all.w ? r.x + r.w : all.w, y1 = r.y + r.h < all.h ? r.y + r.h : all.h;
	if (x1 > x0 && y1 > y0)
		w->damage = rect_or(w->damage, (struct draw_rect){ x0, y0, x1 - x0, y1 - y0 });
}

void gui_redraw(struct gui_window *w)
{
	gui_damage(w, (struct draw_rect){ 0, 0, w->w, w->h });
}

/* --------------------------------------------------------------- windows */

static struct gui_window *find(struct gui *g, uint32_t id)
{
	struct gui_window *w;
	LIST_FOREACH(w, &g->windows, link)
		if (w->id == id)
			return w;
	return NULL;
}

static struct gui_window *new_window(struct gui *g, const struct gui_handlers *h, void *arg,
				     int width, int height)
{
	struct gui_window *w = calloc(1, sizeof(*w));
	if (!w)
		return NULL;
	*w = (struct gui_window){ .g = g, .id = ++g->next_id, .ops = h, .arg = arg,
				  .w = width > 0 ? width : 1, .h = height > 0 ? height : 1 };
	LIST_INSERT_HEAD(&g->windows, w, link);
	return w;
}

struct gui_window *gui_window(struct gui *g, const char *title, int width, int height,
			      const struct gui_handlers *h, void *arg)
{
	struct gui_window *w = new_window(g, h, arg, width, height);
	if (!w)
		return NULL;
	CMD(g, DPY_SURFACE, w->id, DPY_TOPLEVEL, 0, 0, 0);
	cmd_string(g, DPY_TITLE, w->id, title ? title : "");
	g->ntop++;
	flush(g);
	return w;
}

struct gui_window *gui_popup(struct gui_window *parent, int x, int y, int width, int height,
			     const struct gui_handlers *h, void *arg)
{
	struct gui *g = parent->g;
	struct gui_window *w = new_window(g, h, arg, width, height);
	if (!w)
		return NULL;
	w->parent = parent;
	CMD(g, DPY_SURFACE, w->id, DPY_POPUP, parent->id, (uint32_t)x, (uint32_t)y);
	flush(g);
	return w;
}

struct gui_window *gui_panel(struct gui *g, bool bottom, int height,
			     const struct gui_handlers *h, void *arg)
{
	struct gui_window *w = new_window(g, h, arg, g->screen_w, height);
	if (!w)
		return NULL;
	CMD(g, DPY_SURFACE, w->id, DPY_PANEL, 0, bottom, 0);
	g->ntop++;
	flush(g);
	return w;
}

void gui_window_destroy(struct gui_window *w)
{
	struct gui *g = w->g;
	struct gui_window *c, *tmp;
	LIST_FOREACH_SAFE(c, &g->windows, link, tmp)    /* its popups first */
		if (c->parent == w)
			gui_window_destroy(c);
	cmd(g, DPY_DESTROY, w->id, 0, NULL);
	for (int i = 0; i < NBUF; i++)
		free_buf(g, &w->bufs[i]);
	if (!w->parent)
		g->ntop--;
	LIST_REMOVE(w, link);
	free(w);
	flush(g);
}

void gui_size(struct gui_window *w, int *width, int *height)
{
	*width = w->w;
	*height = w->h;
}

void gui_set_title(struct gui_window *w, const char *title)
{
	cmd_string(w->g, DPY_TITLE, w->id, title);
}

void gui_set_min_size(struct gui_window *w, int width, int height)
{
	w->min_w = width;
	w->min_h = height;
	CMD(w->g, DPY_MIN_SIZE, w->id, width, height);
}

/* Ask for a state (DPY_STATE_*) on or off, the rest as it is. */
static void set_state(struct gui_window *w, unsigned bit, bool on)
{
	unsigned st = (w->state & DPY_CF_MAXIMIZED ? DPY_STATE_MAXIMIZED : 0) |
		      (w->state & DPY_CF_FULLSCREEN ? DPY_STATE_FULLSCREEN : 0);
	CMD(w->g, DPY_SET_STATE, w->id, on ? st | bit : st & ~bit);
}

void gui_set_maximized(struct gui_window *w, bool on)
{
	set_state(w, DPY_STATE_MAXIMIZED, on);
}

void gui_set_fullscreen(struct gui_window *w, bool on)
{
	set_state(w, DPY_STATE_FULLSCREEN, on);
}

unsigned gui_state(struct gui_window *w)
{
	return w->state;
}

void gui_decorate(struct gui_window *w, bool by_display)
{
	CMD(w->g, DPY_DECORATION, w->id, by_display ? DPY_DECO_SERVER : DPY_DECO_CLIENT);
}

void gui_set_opaque(struct gui_window *w, bool opaque)
{
	if (w->opaque == opaque)
		return;
	w->opaque = opaque;
	gui_redraw(w);
}

void gui_move(struct gui_window *w)
{
	cmd(w->g, DPY_MOVE, w->id, 0, NULL);
}

void gui_resize(struct gui_window *w, unsigned edges)
{
	CMD(w->g, DPY_RESIZE, w->id, edges);
}

struct gui *gui_of(struct gui_window *w)
{
	return w->g;
}

void gui_set_cursor(struct gui *g, int shape)
{
	CMD(g, DPY_SET_CURSOR, 0, shape, 0, 0);
}

/* ---------------------------------------------------------------- events */

static void configure(struct gui_window *w, const struct dpy_event *e)
{
	int width = e->a ? (int)e->a : w->w, height = e->b ? (int)e->b : w->h;
	if (width < w->min_w)
		width = w->min_w;
	if (height < w->min_h)
		height = w->min_h;
	w->configured = true;
	w->ack = true;
	w->serial = e->x;
	w->state = e->flags;
	if (width != w->w || height != w->h) {
		w->w = width;
		w->h = height;
		if (w->ops && w->ops->resized)
			w->ops->resized(w, width, height, w->arg);
	}
	gui_redraw(w);
}

static void send_copied(struct gui *g, uint32_t offer, uint32_t transfer);

static void event(struct gui *g, const struct dpy_event *e)
{
	if (e->type == DPY_EV_SEND) {
		send_copied(g, e->id, e->b);
		return;
	}
	if (e->type == DPY_EV_CANCELLED) {      /* someone else copied since */
		if (e->id == g->offer) {
			free(g->copied);
			g->copied = NULL;
		}
		return;
	}
	if (e->type == DPY_EV_RELEASE) {
		struct gui_window *w;
		LIST_FOREACH(w, &g->windows, link)
			for (int i = 0; i < NBUF; i++)
				if (w->bufs[i].id == e->id)
					w->bufs[i].busy = false;
		return;
	}
	struct gui_window *w = find(g, e->id);
	if (!w)
		return;                 /* (destroyed since) */
	const struct gui_handlers *h = w->ops;
	struct gui_pointer p = { .x = e->x, .y = e->y };
	switch (e->type) {
	case DPY_EV_CONFIGURE:
		configure(w, e);
		break;
	case DPY_EV_FRAME:
		w->frame_pending = false;
		break;
	case DPY_EV_CLOSE:
		if (h && h->close) {
			h->close(w, w->arg);
		} else {
			bool top = !w->parent;
			gui_window_destroy(w);
			if (top && g->ntop == 0)
				gui_quit(g);
		}
		break;
	case DPY_EV_FOCUS:
		if (h && h->focus)
			h->focus(w, e->a, w->arg);
		break;
	case DPY_EV_KEY:
		if (h && h->key) {
			struct gui_key k = { e->a, e->b, e->flags, "" };
			memcpy(k.text, e->text, sizeof(e->text));
			h->key(w, &k, w->arg);
		}
		break;
	case DPY_EV_ENTER: case DPY_EV_LEAVE: case DPY_EV_MOTION:
	case DPY_EV_BUTTON: case DPY_EV_SCROLL:
		if (!h || !h->pointer)
			break;
		p.type = e->type == DPY_EV_ENTER ? GUI_ENTER : e->type == DPY_EV_LEAVE ? GUI_LEAVE :
			 e->type == DPY_EV_MOTION ? GUI_MOTION :
			 e->type == DPY_EV_BUTTON ? GUI_BUTTON : GUI_SCROLL;
		p.button = e->a;
		p.down = e->b;
		p.scroll = (int32_t)e->a;
		h->pointer(w, &p, w->arg);
		break;
	}
}

/* ------------------------------------------------------------- clipboard */

static void transfer_end(struct gui *g, struct transfer *t)
{
	gui_watch(g, t->fd, 0, NULL, NULL);
	close(t->fd);
	free(t->data);
	*t = (struct transfer){ .fd = -1 };
}

/* The paster's pipe has room: some more of it. */
static void write_more(int fd, unsigned ev, void *arg)
{
	struct transfer *t = arg;
	struct gui *g = t->g;
	size_t n = t->len - t->done < PIPE_BUF ? t->len - t->done : PIPE_BUF;
	/* (pwrite, not write: a paster gone is no reason for SIGPIPE) */
	ssize_t r = n && !(ev & (EPOLLERR | EPOLLHUP)) ? pwrite(fd, t->data + t->done, n, 0) : -1;
	if (r > 0)
		t->done += r;
	if (r <= 0 || t->done == t->len)
		transfer_end(g, t);             /* (the close is the paster's end of file) */
}

/* Someone pastes what we offered: take their pipe, and fill it as it has room. */
static void send_copied(struct gui *g, uint32_t offer, uint32_t id)
{
	flush(g);
	struct ipc_msg m = { .tag = DPY_TRANSFER, .w = { id } };
	char type[64];
	m.rbuf = type;
	m.rmax = sizeof(type);
	if (ipc_rpc(g->h, &m) < 0 || !(m.tag & IPC_TAG_HANDLE))
		return;
	int fd = handle_open(m.w[3], O_WRONLY);
	if (fd < 0) {
		sys_handle_close(m.w[3]);
		return;
	}
	struct transfer *t = NULL;
	for (int i = 0; i < MAX_SENDS && !t; i++)
		if (g->sends[i].fd < 0)
			t = &g->sends[i];
	/* Only text, and only what we still offer; else the paster has nothing. */
	char *copy = t && offer == g->offer && g->copied ? malloc(g->copied_len + 1) : NULL;
	if (!copy) {
		close(fd);
		return;
	}
	memcpy(copy, g->copied, g->copied_len);     /* (it may be copied over meanwhile) */
	*t = (struct transfer){ .fd = fd, .g = g, .data = copy, .len = g->copied_len };
	if (gui_watch(g, fd, EPOLLOUT, write_more, t) < 0)
		transfer_end(g, t);
}

void gui_copy(struct gui *g, const char *text, size_t len)
{
	char *copy = malloc(len + 1);
	if (!copy)
		return;
	memcpy(copy, text, len);
	free(g->copied);
	g->copied = copy;
	g->copied_len = len;
	g->offer = ++g->next_id;
	static const char types[] = TEXT_TYPE "\0text/plain\0";
	uint32_t a[(sizeof(types) + 3) / 4] = { 0 };
	memcpy(a, types, sizeof(types));
	cmd(g, DPY_SET_SELECTION, g->offer, sizeof(a) / 4, a);
	flush(g);
}

static void paste_done(struct gui *g, struct transfer *t, bool ok)
{
	void (*fn)(const char *, size_t, void *) = t->fn;
	void *arg = t->arg;
	char *data = t->data;
	size_t len = t->len;
	t->data = NULL;
	transfer_end(g, t);
	if (data)
		data[len] = '\0';
	fn(ok ? (data ? data : "") : NULL, ok ? len : 0, arg);
	free(data);
}

/* Some of the paste has come (or all: the end of the pipe). */
static void read_more(int fd, unsigned ev, void *arg)
{
	(void)ev;
	struct transfer *t = arg;
	if (t->len == t->cap) {
		size_t cap = t->cap ? t->cap * 2 : 4096;
		char *d = cap <= GUI_PASTE_MAX ? realloc(t->data, cap + 1) : NULL;
		if (!d) {                       /* (too much: what came) */
			paste_done(t->g, t, true);
			return;
		}
		t->data = d;
		t->cap = cap;
	}
	ssize_t r = read(fd, t->data + t->len, t->cap - t->len);
	if (r > 0)
		t->len += r;
	else
		paste_done(t->g, t, r == 0);
}

/* Which text type the clipboard has: ours, plain text, or none (NULL). */
static const char *text_type(struct gui *g)
{
	static char types[256];
	struct ipc_msg m = { .tag = DPY_SELECTION_TYPES, .rbuf = types, .rmax = sizeof(types) - 1 };
	if (ipc_rpc(g->h, &m) < 0)
		return NULL;
	types[m.rlen < sizeof(types) - 1 ? m.rlen : sizeof(types) - 1] = '\0';
	const char *found = NULL;
	for (size_t i = 0; i < m.rlen; i += strlen(types + i) + 1) {
		if (strcmp(types + i, TEXT_TYPE) == 0)
			return TEXT_TYPE;
		if (strcmp(types + i, "text/plain") == 0)
			found = "text/plain";
	}
	return found;
}

int gui_paste(struct gui *g, void (*done)(const char *text, size_t len, void *arg), void *arg)
{
	flush(g);                       /* (our own copy, if we just made one, first) */
	struct transfer *t = NULL;
	for (int i = 0; i < MAX_PASTES && !t; i++)
		if (g->pastes[i].fd < 0)
			t = &g->pastes[i];
	const char *type = t ? text_type(g) : NULL;
	int fds[2];
	if (!type || pipe(fds) < 0) {
		done(NULL, 0, arg);
		return type ? -errno : 0;
	}
	/* The owner will close its copy of the write end: tell the pipe so. */
	int wh = fd_handle(fds[1]);
	struct ipc_msg ref = { .tag = FILE_DUP };
	ipc_call(wh, &ref);
	struct ipc_msg m = { .tag = DPY_RECEIVE | IPC_TAG_HANDLE, .w = { 0, 0, 0, wh },
			     .sbuf = type, .slen = strlen(type) };
	long r = ipc_rpc(g->h, &m);
	if (r < 0) {                    /* (no owner will close it) */
		ref = (struct ipc_msg){ .tag = FILE_CLOSE };
		ipc_call(wh, &ref);
	}
	close(fds[1]);
	*t = (struct transfer){ .fd = fds[0], .g = g, .fn = done, .arg = arg };
	if (r < 0 || gui_watch(g, fds[0], EPOLLIN, read_more, t) < 0) {
		t->fd = fds[0];
		paste_done(g, t, false);
		return r < 0 ? (int)r : -ENOSPC;
	}
	return 0;
}

/* ------------------------------------------------------------------ loop */

struct gui *gui_open(void)
{
	int svc = ns_lookup("display", false);
	if (svc < 0) {
		errno = -svc;
		return NULL;
	}
	struct gui *g = calloc(1, sizeof(*g));
	struct ipc_msg m = { .tag = DPY_OPEN };
	long r = g ? ipc_rpc(svc, &m) : -ENOMEM;
	if (r == 0 && !(m.tag & IPC_TAG_HANDLE))
		r = -EPROTO;
	struct ipc_msg info = { .tag = DPY_INFO };
	if (r == 0 && ipc_rpc(svc, &info) == 0) {
		g->screen_w = info.w[1];
		g->screen_h = info.w[2];
	}
	sys_handle_close(svc);
	if (r < 0) {
		free(g);
		errno = -r;
		return NULL;
	}
	g->h = m.w[3];
	g->fd = handle_open(g->h, O_RDWR);
	g->ep = epoll_create1(0);
	struct epoll_event ev = { .events = EPOLLIN, .data.fd = g->fd };
	if (g->fd < 0 || g->ep < 0 || epoll_ctl(g->ep, EPOLL_CTL_ADD, g->fd, &ev) < 0) {
		if (g->fd >= 0)
			close(g->fd);
		free(g);
		return NULL;
	}
	for (int i = 0; i < MAX_WATCH; i++)
		g->watches[i].fd = -1;
	for (int i = 0; i < MAX_SENDS; i++)
		g->sends[i].fd = -1;
	for (int i = 0; i < MAX_PASTES; i++)
		g->pastes[i].fd = -1;
	LIST_INIT(&g->windows);
	return g;
}

void gui_close(struct gui *g)
{
	while (!LIST_EMPTY(&g->windows))
		gui_window_destroy(LIST_FIRST(&g->windows));
	flush(g);
	for (int i = 0; i < MAX_SENDS; i++)
		if (g->sends[i].fd >= 0)
			close(g->sends[i].fd);
	for (int i = 0; i < MAX_PASTES; i++)
		if (g->pastes[i].fd >= 0)
			close(g->pastes[i].fd);
	free(g->copied);
	close(g->ep);
	close(g->fd);           /* (the handle with it) */
	free(g);
}

void gui_screen_size(struct gui *g, int *width, int *height)
{
	*width = g->screen_w;
	*height = g->screen_h;
}

void gui_quit(struct gui *g)
{
	g->quit = true;
}

int gui_timer(struct gui *g, int ms, bool repeat, void (*fn)(void *arg), void *arg)
{
	for (int i = 0; i < MAX_TIMERS; i++) {
		struct timer *t = &g->timers[i];
		if (t->id)
			continue;
		uint64_t ns = (uint64_t)(ms > 0 ? ms : 0) * 1000000;
		*t = (struct timer){ .id = ++g->next_timer, .when = sys_clock() + ns,
				     .every = repeat ? ns : 0, .fn = fn, .arg = arg };
		if (repeat && !ns)
			t->every = 1000000;     /* (not every instant) */
		return t->id;
	}
	return -ENOSPC;
}

/* When the time of day's next second starts, as a sys_clock() time (and a little after). */
static uint64_t next_second(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	return sys_clock() + (1000000000 - ts.tv_nsec) + 1000000;
}

int gui_every_second(struct gui *g, void (*fn)(void *arg), void *arg)
{
	int id = gui_timer(g, 1000, true, fn, arg);
	for (int i = 0; id > 0 && i < MAX_TIMERS; i++) {
		if (g->timers[i].id == id) {
			g->timers[i].on_second = true;
			g->timers[i].when = next_second();
		}
	}
	return id;
}

void gui_timer_cancel(struct gui *g, int id)
{
	for (int i = 0; i < MAX_TIMERS; i++)
		if (g->timers[i].id == id)
			g->timers[i].id = 0;
}

int gui_watch(struct gui *g, int fd, unsigned events, void (*fn)(int fd, unsigned ev, void *arg),
	      void *arg)
{
	struct watch *free_one = NULL;
	for (int i = 0; i < MAX_WATCH; i++) {
		struct watch *w = &g->watches[i];
		if (w->fd == fd) {
			epoll_ctl(g->ep, EPOLL_CTL_DEL, fd, NULL);
			w->fd = -1;
		}
		if (w->fd < 0 && !free_one)
			free_one = w;
	}
	if (!events)
		return 0;
	if (!free_one)
		return -ENOSPC;
	struct epoll_event ev = { .events = events, .data.fd = fd };
	if (epoll_ctl(g->ep, EPOLL_CTL_ADD, fd, &ev) < 0)
		return -errno;
	*free_one = (struct watch){ fd, fn, arg };
	return 0;
}

/* Run the timers that are due; how long until the next, in ms (-1: none). */
static int run_timers(struct gui *g)
{
	uint64_t now = sys_clock(), next = 0;
	for (int i = 0; i < MAX_TIMERS; i++) {
		struct timer *t = &g->timers[i];
		if (t->id && t->when <= now) {
			void (*fn)(void *) = t->fn;
			void *arg = t->arg;
			if (t->on_second)
				t->when = next_second();
			else if (t->every)
				t->when = now + t->every - (now - t->when) % t->every;
			else
				t->id = 0;
			fn(arg);
		}
	}
	for (int i = 0; i < MAX_TIMERS; i++)
		if (g->timers[i].id && (!next || g->timers[i].when < next))
			next = g->timers[i].when;
	if (!next)
		return -1;
	now = sys_clock();
	return next <= now ? 0 : (int)((next - now + 999999) / 1000000);
}

int gui_dispatch(struct gui *g, int timeout_ms)
{
	struct gui_window *w, *tmp;
	LIST_FOREACH_SAFE(w, &g->windows, link, tmp)
		draw_frame(w);
	flush(g);
	if (g->dead)
		return -1;

	int t = run_timers(g);
	if (t >= 0 && (timeout_ms < 0 || t < timeout_ms))
		timeout_ms = t;
	struct epoll_event ev[MAX_WATCH + 1];
	int n = epoll_wait(g->ep, ev, MAX_WATCH + 1, timeout_ms);
	for (int i = 0; i < n; i++) {
		if (ev[i].data.fd == g->fd) {
			struct dpy_event e[64];
			ssize_t r = read(g->fd, e, sizeof(e));
			if (r < 0) {
				g->dead = true;
				return -1;
			}
			for (ssize_t j = 0; j < r / (ssize_t)sizeof(e[0]); j++)
				event(g, &e[j]);
			continue;
		}
		for (int k = 0; k < MAX_WATCH; k++)
			if (g->watches[k].fd == ev[i].data.fd && g->watches[k].fn)
				g->watches[k].fn(ev[i].data.fd, ev[i].events, g->watches[k].arg);
	}
	run_timers(g);
	LIST_FOREACH_SAFE(w, &g->windows, link, tmp)
		draw_frame(w);
	flush(g);
	return g->dead ? -1 : 0;
}

int gui_run(struct gui *g)
{
	while (!g->quit)
		if (gui_dispatch(g, -1) < 0)
			return -1;
	flush(g);
	return 0;
}
