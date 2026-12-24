/*
 * display: windows on the screen (<inix/display.h> is the protocol).
 *
 * The display is one of the seat's sessions (servers/seat), terminal 5:
 * it draws on the screen while that is shown (Ctrl-Alt-F5), and gets the
 * keyboard and the mouse then.  Clients connect with DPY_OPEN, which any
 * process may ask for, and draw in memory they share with us; what each
 * client sees of the rest is only its own surfaces and the input given
 * to them, so that one client cannot watch another's keys.
 *
 * Each connection is a slot in clients[], named by the badge of its
 * handle.  We learn of a client's death by ipc_watch, which only says
 * that one of them died: each is then asked after (by kill(pid, 0)) and
 * the dead ones' windows go.  A client that does not read its events
 * fast enough, or sends a command that is wrong, is cut off: its windows
 * go, and its connection answers -EPROTO.
 *
 * compose.c draws, wm.c manages windows and the pointer; here are the
 * clients, their requests and their events, and what a commit does.
 */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/spawn.h>
#include <inix/sys.h>
#include <inix/sys/memobj.h>
#include "display.h"

#define BADGE_SEAT      2       /* the seat's, to notify us */
#define BADGE_CLIENT    16      /* + the slot */
#define NOTIFY_SEAT     0x1
#define NOTIFY_CLIENT   0x2     /* a client's process exited */
#define MAX_SIZE        8192    /* of a buffer, either way */

struct surface_list stack = TAILQ_HEAD_INITIALIZER(stack);
struct kbd kbd;
static struct kbd_map keymap;
static struct client clients[MAX_CLIENTS];
static int endpoint;
static int seat = -1;

static uint32_t clamp_size(uint32_t v)
{
	return v < MAX_SIZE ? v : MAX_SIZE;
}

/* ---------------------------------------------------------------- events */

void send_event(struct client *c, const struct dpy_event *e)
{
	if (c->dead || c->overflow)
		return;
	if (e->type == DPY_EV_MOTION && c->ev_count) {  /* one motion for many */
		struct dpy_event *last = &c->events[(c->ev_head + c->ev_count - 1) % EVENT_QUEUE];
		if (last->type == DPY_EV_MOTION && last->id == e->id) {
			*last = *e;
			return;
		}
	}
	if (c->ev_count == EVENT_QUEUE) {
		c->overflow = true;     /* (ended once we are done with it) */
		return;
	}
	c->events[(c->ev_head + c->ev_count++) % EVENT_QUEUE] = *e;
}

void send_all(const struct dpy_event *e)
{
	for (int i = 0; i < MAX_CLIENTS; i++)
		if (clients[i].used)
			send_event(&clients[i], e);
}

static unsigned ready(const struct client *c)
{
	return c->dead ? EPOLLIN | EPOLLHUP | EPOLLERR : EPOLLOUT | (c->ev_count ? EPOLLIN : 0);
}

/* Take up to max bytes of events into buf; returns how many bytes. */
static size_t take_events(struct client *c, struct dpy_event *buf, size_t max)
{
	size_t n = 0;
	while (c->ev_count && (n + 1) * sizeof(*buf) <= max) {
		buf[n++] = c->events[c->ev_head];
		c->ev_head = (c->ev_head + 1) % EVENT_QUEUE;
		c->ev_count--;
	}
	return n * sizeof(*buf);
}

/* Give a waiting reader (and pollers) what has come. */
static void serve(struct client *c)
{
	static struct dpy_event buf[EVENT_QUEUE];
	if (c->reader && (c->ev_count || c->dead)) {
		struct ipc_msg m = { .w = { (uint64_t)-EPROTO } };
		if (!c->dead) {
			m.slen = take_events(c, buf, c->reader_max);
			m.sbuf = buf;
			m.w[0] = m.slen;
		}
		ipc_reply(c->reader, &m);
		c->reader = 0;
	}
	if (c->watchers.first && (ready(c) & EPOLLIN))
		server_wake(&c->watchers, ready(c));
}

bool frames_wanted(void)
{
	struct surface *s;
	TAILQ_FOREACH(s, &stack, stack)
		if (s->frame_done)
			return true;
	return false;
}

void frames_shown(uint32_t ms)
{
	struct surface *s;
	TAILQ_FOREACH(s, &stack, stack) {
		if (s->frame_done) {
			s->frame_done = false;
			send_event(s->c, &(struct dpy_event){ .type = DPY_EV_FRAME, .id = s->id,
							      .a = ms });
		}
	}
}

/* --------------------------------------------------------------- buffers */

static struct buffer *find_buffer(struct client *c, uint32_t id)
{
	for (int i = 0; id && i < MAX_BUFFERS; i++)
		if (c->buffers[i].id == id && !c->buffers[i].destroyed)
			return &c->buffers[i];
	return NULL;
}

static void buffer_unref(struct buffer *b)
{
	if (b && --b->refs == 0) {
		sys_vm_free(b->map, b->map_size);
		*b = (struct buffer){ 0 };
	}
}

/* DPY_BUFFER: w0: id | offset << 32, w1: width | height << 32, w2: stride | format << 32. */
static long new_buffer(struct client *c, struct ipc_msg *req)
{
	int h = server_take_handle(req);
	if (h < 0)
		return h;
	uint32_t id = req->w[0], offset = req->w[0] >> 32;
	uint32_t w = req->w[1], ht = req->w[1] >> 32;
	uint32_t stride = req->w[2], format = req->w[2] >> 32;
	size_t first = offset & ~4095u, skip = offset - first;
	size_t map = (skip + (size_t)stride * ht + 4095) & ~(size_t)4095;
	struct buffer *b = NULL;
	long r, have = sys_memobj_size(h);

	for (int i = 0; i < MAX_BUFFERS && !b; i++)
		if (!c->buffers[i].id)
			b = &c->buffers[i];
	if (!b)
		r = -ENOSPC;
	else if (!id || find_buffer(c, id) || !w || !ht || w > MAX_SIZE || ht > MAX_SIZE ||
		 stride < w * 4 || stride % 4 || offset % 4 || format > DPY_XRGB8888)
		r = -EINVAL;
	else if (have < 0 || (size_t)have < first + map)
		r = have < 0 ? have : -EINVAL;
	else if ((r = sys_vm_map_obj(h, first, map, PROT_READ)) >= 0) {
		*b = (struct buffer){ .c = c, .id = id, .map = (void *)r, .map_size = map,
				      .pixels = (const uint32_t *)((char *)r + skip),
				      .width = w, .height = ht, .stride = stride / 4,
				      .format = format, .refs = 1 };
		r = 0;
	}
	sys_handle_close(h);    /* (the mapping keeps the pages) */
	return r;
}

/* -------------------------------------------------------------- surfaces */

static struct surface *find_surface(struct client *c, uint32_t id)
{
	for (int i = 0; id && i < MAX_SURFACES; i++)
		if (c->surfaces[i].id == id)
			return &c->surfaces[i];
	return NULL;
}

/* A surface has finished with its buffer: the client may draw in it again. */
static void release(struct surface *s, struct buffer *b)
{
	if (!b->destroyed)
		send_event(s->c, &(struct dpy_event){ .type = DPY_EV_RELEASE, .id = b->id });
	buffer_unref(b);
}

static void state_clear(struct surface_state *st)
{
	buffer_unref(st->buf);
	*st = (struct surface_state){ 0 };
}

/* Does a commit of s wait for its parent's?  (So it does if its parent's does.) */
static bool synchronised(const struct surface *s)
{
	for (; s && s->role == DPY_SUBSURFACE; s = s->parent)
		if (s->sync)
			return true;
	return false;
}

/* Make st the surface's state. */
static void apply(struct surface *s, struct surface_state *st)
{
	if (st->attach) {
		struct buffer *old = s->buf, *b = st->buf;
		struct rect was = s->r;
		if (b == old) {
			buffer_unref(b);        /* (attach's reference: it has one) */
		} else {
			s->buf = b;
			if (b) {
				s->r.w = b->width;
				s->r.h = b->height;
			}
			if (s->mapped && b && (b->width != was.w || b->height != was.h))
				wm_resized(s, was);
			wm_update(s);
			if (old)
				release(s, old);
		}
		if (s->c->cursor == s)
			wm_cursor_changed(s->c);
	}
	if (s->mapped && st->damage.w > 0)
		damage_surface(s, st->damage);
	if (st->frame)
		s->frame_done = true;
	*st = (struct surface_state){ 0 };
}

/* s's state was applied: so is what its subsurfaces kept for that. */
static void apply_children(struct surface *s)
{
	struct client *c = s->c;
	for (int i = 0; i < MAX_SURFACES; i++) {
		struct surface *p = &c->surfaces[i];
		if (!p->id || p->parent != s || p->role != DPY_SUBSURFACE)
			continue;
		if (p->move_pending) {
			p->move_pending = false;
			p->sx = p->next_sx;
			p->sy = p->next_sy;
			wm_moved(p);
		}
		if (p->has_cached) {
			p->has_cached = false;
			apply(p, &p->cached);
			apply_children(p);
		}
	}
}

/* COMMIT. */
static void commit(struct surface *s)
{
	if (!synchronised(s)) {
		apply(s, &s->pending);
		apply_children(s);
		return;
	}
	struct surface_state *p = &s->pending, *c = &s->cached;   /* keep it, on top */
	if (p->attach) {
		buffer_unref(c->buf);
		c->buf = p->buf;
		c->attach = true;
	}
	c->damage = rect_or(c->damage, p->damage);
	c->frame |= p->frame;
	*p = (struct surface_state){ 0 };
	s->has_cached = true;
}

static void destroy_surface(struct surface *s)
{
	struct client *c = s->c;
	for (int i = 0; i < MAX_SURFACES; i++) {        /* its popups and parts go off */
		struct surface *p = &c->surfaces[i];
		if (p->id && p->parent == s) {
			if (p->role == DPY_POPUP)
				send_event(c, &(struct dpy_event){ .type = DPY_EV_CLOSE, .id = p->id });
			p->parent = NULL;
			wm_update(p);
		}
	}
	if (c->cursor == s) {
		c->cursor = NULL;
		wm_cursor_changed(c);
	}
	wm_gone(s);
	if (s->buf)
		release(s, s->buf);
	state_clear(&s->pending);
	state_clear(&s->cached);
	*s = (struct surface){ 0 };
}

static bool new_surface(struct client *c, uint32_t id, size_t n, const uint32_t *a)
{
	if (find_surface(c, id) || !id || n < 4 || a[0] < DPY_TOPLEVEL || a[0] > DPY_PANEL)
		return false;
	struct surface *parent = find_surface(c, a[1]), *s = NULL;
	bool child = a[0] == DPY_POPUP || a[0] == DPY_SUBSURFACE;
	if (child != (parent != NULL) || (parent && parent->role == DPY_CURSOR))
		return false;
	for (int i = 0; i < MAX_SURFACES && !s; i++)
		if (!c->surfaces[i].id)
			s = &c->surfaces[i];
	if (!s)
		return false;
	*s = (struct surface){ .c = c, .id = id, .role = a[0], .parent = parent,
			       .sx = (int32_t)a[2], .sy = (int32_t)a[3], .acked = true,
			       .sync = true, .decorated = a[0] == DPY_TOPLEVEL };
	if (s->role == DPY_PANEL)
		s->sx = a[2] != 0;              /* (the edge) */
	if (s->role == DPY_TOPLEVEL || s->role == DPY_POPUP)
		wm_configure(s, 0, 0);
	else if (s->role == DPY_PANEL)
		wm_configure(s, screen_w, 0);   /* (its height is its own) */
	return true;
}

/* A string argument, to the command's end. */
static void string(char *dst, const uint32_t *a, size_t n)
{
	n *= 4;
	if (n > TITLE_MAX - 1)
		n = TITLE_MAX - 1;
	memcpy(dst, a, n);
	dst[n] = '\0';
}

/* One command of a batch; false if it was wrong. */
static bool command(struct client *c, const struct dpy_cmd *cmd)
{
	const uint32_t *a = (const uint32_t *)(cmd + 1);
	size_t n = (cmd->size - sizeof(*cmd)) / 4;
	struct surface *s = find_surface(c, cmd->id);

	switch (cmd->op) {
	case DPY_SURFACE:
		return new_surface(c, cmd->id, n, a);
	case DPY_DESTROY_BUFFER: {
		struct buffer *b = find_buffer(c, cmd->id);
		if (!b)
			return false;
		b->destroyed = true;
		buffer_unref(b);
		return true;
	}
	case DPY_SET_CURSOR:
		if (n < 3 || (cmd->id && (!s || s->role != DPY_CURSOR)))
			return false;
		c->cursor = s;
		c->cursor_shape = a[0] < DPY_CURSOR_SHAPES ? a[0] : DPY_CURSOR_ARROW;
		c->hot_x = clamp_size(a[1]);
		c->hot_y = clamp_size(a[2]);
		wm_cursor_changed(c);
		return true;
	case DPY_SET_SELECTION:
		return clip_offer(c, cmd->id, (const char *)a, n * 4);
	}
	if (!s)
		return false;
	switch (cmd->op) {
	case DPY_ATTACH: {
		struct buffer *b = n >= 1 ? find_buffer(c, a[0]) : NULL;
		if (n < 1 || (a[0] && !b))
			return false;
		buffer_unref(s->pending.buf);
		s->pending.buf = b;
		s->pending.attach = true;
		if (b)
			b->refs++;
		return true;
	}
	case DPY_DAMAGE:
		if (n < 4)
			return false;
		s->pending.damage = rect_or(s->pending.damage,
					    (struct rect){ clamp_size(a[0]), clamp_size(a[1]),
							   clamp_size(a[2]), clamp_size(a[3]) });
		return true;
	case DPY_TITLE:
		string(s->title, a, n);
		wm_title(s);
		return true;
	case DPY_APP_ID:
		string(s->app_id, a, n);
		return true;
	case DPY_MIN_SIZE:
		if (n < 2)
			return false;
		s->min_w = clamp_size(a[0]);
		s->min_h = clamp_size(a[1]);
		return true;
	case DPY_GEOMETRY:
		if (n < 4)
			return false;
		s->geom = (struct rect){ clamp_size(a[0]), clamp_size(a[1]),
					 clamp_size(a[2]), clamp_size(a[3]) };
		return true;
	case DPY_FRAME:
		s->pending.frame = true;
		return true;
	case DPY_ACK_CONFIGURE:
		if (n >= 1 && a[0] == s->serial && !s->acked)
			wm_acked(s);
		return true;
	case DPY_COMMIT:
		commit(s);
		return true;
	case DPY_DESTROY:
		destroy_surface(s);
		return true;
	case DPY_DECORATION:
		if (n < 1 || s->role != DPY_TOPLEVEL)
			return false;
		wm_decorate(s, a[0] == DPY_DECO_SERVER);
		return true;
	case DPY_SET_STATE:
		if (n < 1 || s->role != DPY_TOPLEVEL)
			return false;
		wm_set_state(s, a[0] & (DPY_STATE_MAXIMIZED | DPY_STATE_FULLSCREEN));
		return true;
	case DPY_MOVE:
		wm_interactive(s, 0);   /* (refused without a button held: no matter) */
		return true;
	case DPY_RESIZE:
		if (n < 1)
			return false;
		if (a[0] & 0xf)
			wm_interactive(s, a[0] & 0xf);
		return true;
	case DPY_SUB_POSITION:
		if (n < 2 || s->role != DPY_SUBSURFACE)
			return false;
		s->next_sx = (int32_t)a[0];
		s->next_sy = (int32_t)a[1];
		s->move_pending = true;
		return true;
	case DPY_SUB_SYNC:
		if (n < 1 || s->role != DPY_SUBSURFACE)
			return false;
		s->sync = a[0] != 0;
		if (s->has_cached && !synchronised(s)) {        /* what it kept, now */
			s->has_cached = false;
			apply(s, &s->cached);
			apply_children(s);
		}
		return true;
	}
	return false;
}

/* ---------------------------------------------------------------- clients */

/* Cut a client off: its windows go; its connection answers -EPROTO. */
static void end_client(struct client *c)
{
	if (c->dead)
		return;
	clip_gone(c);
	for (int i = 0; i < MAX_SURFACES; i++)
		if (c->surfaces[i].id)
			destroy_surface(&c->surfaces[i]);
	for (int i = 0; i < MAX_BUFFERS; i++)
		if (c->buffers[i].id && !c->buffers[i].destroyed) {
			c->buffers[i].destroyed = true;
			buffer_unref(&c->buffers[i]);
		}
	c->dead = true;
	c->ev_count = 0;
}

/* The slot is free again (closed, or the process is gone). */
static void free_client(struct client *c)
{
	end_client(c);
	serve(c);               /* (a read waiting in another thread: -EPROTO) */
	server_unwatch(&c->watchers);
	*c = (struct client){ 0 };
}

static long open_client(struct ipc_msg *req, struct ipc_msg *reply)
{
	struct cred cr;
	int pid = sys_ipc_cred(req->token, &cr);
	if (pid < 0)
		return pid;
	for (int i = 0; i < MAX_CLIENTS; i++) {
		struct client *c = &clients[i];
		if (c->used)
			continue;
		int h = sys_handle_dup(endpoint, BADGE_CLIENT + i);
		if (h < 0)
			return h;
		long r = sys_ipc_watch(req->token, endpoint, NOTIFY_CLIENT);
		if (r < 0) {
			sys_handle_close(h);
			return r;
		}
		*c = (struct client){ .used = true, .pid = pid, .refs = 1 };
		reply->tag |= IPC_TAG_HANDLE;
		reply->w[3] = h;
		return 0;
	}
	return -ENOSPC;
}

static long client_request(struct client *c, struct ipc_msg *req, const void *buf,
			   struct ipc_msg *reply)
{
	static struct dpy_event events[EVENT_QUEUE];
	switch (IPC_LABEL(req->tag)) {
	case FILE_DUP:
		c->refs++;
		return 0;
	case FILE_CLOSE:
		if (--c->refs == 0)
			free_client(c);
		return 0;
	case FILE_POLL:
		return server_poll(&c->watchers, req, ready(c));
	}
	if (c->dead)
		return -EPROTO;
	switch (IPC_LABEL(req->tag)) {
	case FILE_READ:
		if (req->w[1] < sizeof(struct dpy_event))
			return -EINVAL;
		if (c->ev_count) {
			reply->slen = take_events(c, events, req->w[1]);
			reply->sbuf = events;
			return reply->slen;
		}
		if (req->w[2] & IO_NOWAIT)
			return -EAGAIN;
		if (c->reader)
			return -EBUSY;
		c->reader = req->token;
		c->reader_max = req->w[1];
		return SERVER_DEFER;
	case DPY_INFO:
		reply->w[1] = screen_w;
		reply->w[2] = screen_h;
		return 0;
	case DPY_BUFFER:
		return new_buffer(c, req);
	case DPY_SELECTION_TYPES:
		return clip_types(reply);
	case DPY_RECEIVE:
		return clip_receive(req, buf, req->rlen);
	case DPY_TRANSFER:
		return clip_transfer(c, (uint32_t)req->w[0], reply);
	case DPY_BATCH:
		for (size_t off = 0; off < req->rlen;) {
			const struct dpy_cmd *cmd = (const void *)((const char *)buf + off);
			if (req->rlen - off < sizeof(*cmd) || cmd->size < sizeof(*cmd) ||
			    cmd->size % 4 || cmd->size > req->rlen - off || !command(c, cmd)) {
				end_client(c);
				return -EPROTO;
			}
			off += cmd->size;
		}
		return 0;
	}
	return -ENOSYS;
}

/* Some client's process died: which? */
static void reap_clients(void)
{
	for (int i = 0; i < MAX_CLIENTS; i++)
		if (clients[i].used && sys_kill(clients[i].pid, 0) == -ESRCH)
			free_client(&clients[i]);
}

/* ------------------------------------------------------------------ seat */

static void get_keymap(void)
{
	static char text[32768];
	static struct kbd_map m;
	const char *why;
	struct ipc_msg req = { .tag = SEAT_GET_KEYMAP, .rbuf = text, .rmax = sizeof(text) };
	if (ipc_rpc(seat, &req) < 0)
		return;
	if (req.rlen == 0) {
		kbd.map = kbd_us();
	} else if (kbd_parse(&m, text, req.rlen, &why) == 0) {
		keymap = m;
		kbd.map = &keymap;
	}
}

static void active(bool on)
{
	compose_active(on);
	wm_active(on);
}

static void seat_input(void)
{
	static struct input_event ev[256];
	long n;
	do {
		struct ipc_msg m = { .tag = SEAT_FETCH, .rbuf = ev, .rmax = sizeof(ev) };
		if ((n = ipc_rpc(seat, &m)) <= 0)
			return;
		for (long i = 0; i < n; i++) {
			if (ev[i].type != EV_SEAT)
				wm_input(&ev[i]);
			else if (ev[i].code == SEAT_ACTIVE)
				active(true);
			else if (ev[i].code == SEAT_INACTIVE)
				active(false);
			else if (ev[i].code == SEAT_KEYMAP_CHANGED)
				get_keymap();
		}
	} while (n == (long)(sizeof(ev) / sizeof(ev[0])));
}

/* Our session of the seat, from init. */
static int attach_seat(int h)
{
	int notify = sys_handle_dup(endpoint, BADGE_SEAT);
	struct ipc_msg m = { .tag = SEAT_ATTACH | IPC_TAG_HANDLE, .w = { NOTIFY_SEAT, 0, 0, notify } };
	long r = notify < 0 ? notify : ipc_rpc(h, &m);
	if (notify >= 0)
		sys_handle_close(notify);
	if (r < 0)
		return r;
	seat = h;
	get_keymap();
	return 0;
}

/* ------------------------------------------------------------- requests */

static bool from_root(const struct ipc_msg *req)
{
	struct cred cr;
	return req->token && sys_ipc_cred(req->token, &cr) >= 0 && cr.uid == 0;
}

/* DPY_SCREENSHOT: the whole picture, into the memory object sent. */
static long screenshot(struct ipc_msg *req, struct ipc_msg *reply)
{
	int h = server_take_handle(req);
	if (h < 0)
		return h;
	size_t size = (size_t)screen_w * screen_h * 4, map = (size + 4095) & ~(size_t)4095;
	long have = sys_memobj_size(h), r = have < 0 ? have : (size_t)have < map ? -EINVAL : 0;
	if (r == 0 && (r = sys_vm_map_obj(h, 0, map, PROT_READ | PROT_WRITE)) >= 0) {
		compose_all((uint32_t *)r, req->w[0] & DPY_SHOT_POINTER);
		sys_vm_free((void *)r, map);
		reply->w[1] = screen_w;
		reply->w[2] = screen_h;
		r = 0;
	}
	sys_handle_close(h);
	return r;
}

static long display_request(struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	if (IPC_LABEL(req->tag) == IPC_LABEL_NOTIFY) {
		if (req->w[0] & NOTIFY_SEAT)
			seat_input();
		if (req->w[0] & NOTIFY_CLIENT)
			reap_clients();
		return 0;
	}
	if (req->badge == BADGE_SERVICE) {
		switch (IPC_LABEL(req->tag)) {
		case DPY_OPEN:
			return open_client(req, reply);
		case DPY_INFO:
			reply->w[1] = screen_w;
			reply->w[2] = screen_h;
			return 0;
		case DPY_SCREENSHOT:
			return from_root(req) ? screenshot(req, reply) : -EPERM;
		}
		return -ENOSYS;
	}
	uint64_t i = req->badge - BADGE_CLIENT;
	if (req->badge < BADGE_CLIENT || i >= MAX_CLIENTS || !clients[i].used)
		return -EBADF;
	return client_request(&clients[i], req, buf, reply);
}

/* After anything: end the clients that fell behind; give the rest their events. */
static void settle(void)
{
	for (int i = 0; i < MAX_CLIENTS; i++) {
		struct client *c = &clients[i];
		if (!c->used)
			continue;
		if (c->overflow) {
			c->overflow = false;
			end_client(c);
		}
		serve(c);
	}
}

static long request(struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	long r = display_request(req, buf, reply);
	settle();
	return r;
}

static uint64_t tick(uint64_t now)
{
	uint64_t next = compose_tick(now);
	settle();
	return next;
}

int main(void)
{
	static char buf[IPC_MAX_BULK];
	endpoint = sys_endpoint_create();
	kbd_init(&kbd, NULL);

	/* init gives us the "framebuffer" and our session of the "seat". */
	if (compose_init(startup_handle("framebuffer")) < 0) {
		printf("display: no framebuffer to draw on\n");
		return 1;
	}
	wm_init();
	int r = attach_seat(startup_handle("seat"));
	if (r < 0)
		printf("display: no keyboard or mouse: %s\n", strerror(-r));
	server_announce(endpoint);
	server_run_timer(endpoint, buf, sizeof(buf), request, tick);
}
