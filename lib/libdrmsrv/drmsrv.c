/*
 * libdrmsrv: DRM's mode objects, clients and requests, for graphics
 * drivers (see <inix/drmsrv.h>).
 *
 * Every mode object (CRTC, encoder, connector, plane, framebuffer,
 * property) has an id from one space, as on Linux, kept in objs[].
 * Each open of card0, or of the render node, is a struct drm_file: its
 * buffers by GEM handle, the events it has to read, whether it asked
 * for universal planes.  A render node's file may only make and use
 * buffers (the requests marked DRM_REQ_RENDER), and is never the master.
 * Framebuffers belong to the file that made them and go with it.
 *
 * The master is the one client that may set modes, as on Linux; and
 * the console's clients (<inix/drm.h>) may while there is none.  They
 * are told when there comes to be a master, or none, and when the
 * driver says the outputs changed (drm_hotplug).
 *
 * A request (FILE_IOCTL) comes as the struct and the arrays the table
 * in the C library says (<inix/drm.h>); do_ioctl finds where each array
 * is, or where one going back is to be put, calls the request's
 * function, and packs the reply.
 */
#include <asm/ioctl.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <syslog.h>
#include <drm/drm_fourcc.h>
#include <linux/dma-buf.h>
#include <inix/drm.h>
#include <inix/drmsrv.h>
#include <inix/fs.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/server.h>
#include <inix/sys.h>
#include <inix/thread.h>
#include <inix/sys/memobj.h>
#include <inix/sys/ucred.h>

#define MAX_OUTPUTS     4               /* CRTCs, encoders, connectors */
#define EVENTS_MAX      4096            /* bytes of events a file keeps unread */
#define MAX_ARG         512             /* the largest request struct */

static const struct drm_driver *drv;

/* ------------------------------------------------------- mode objects */

struct obj {
	uint32_t type;                  /* DRM_MODE_OBJECT_*, 0: free */
	void *p;
};

static struct obj *objs;                /* by id - 1 */
static uint32_t nobjs;

/* A new id for p (0 if there is no memory). */
static uint32_t obj_add(uint32_t type, void *p)
{
	uint32_t i;
	for (i = 0; i < nobjs && objs[i].type; i++)
		;
	if (i == nobjs) {
		uint32_t n = nobjs ? 2 * nobjs : 32;
		struct obj *o = realloc(objs, n * sizeof(*o));
		if (!o)
			return 0;
		memset(o + nobjs, 0, (n - nobjs) * sizeof(*o));
		objs = o;
		nobjs = n;
	}
	objs[i] = (struct obj){ type, p };
	return i + 1;
}

static void *obj_find(uint32_t id, uint32_t type)
{
	if (id == 0 || id > nobjs || !objs[id - 1].type)
		return NULL;
	if (type != DRM_MODE_OBJECT_ANY && objs[id - 1].type != type)
		return NULL;
	return objs[id - 1].p;
}

static void obj_remove(uint32_t id)
{
	objs[id - 1] = (struct obj){ 0 };
}

static struct drm_crtc *crtcs[MAX_OUTPUTS];
static struct drm_encoder *encoders[MAX_OUTPUTS];
static struct drm_connector *connectors[MAX_OUTPUTS];
static unsigned ncrtcs, nencoders, nconnectors;

static void *must_alloc(size_t size)
{
	void *p = calloc(1, size);
	if (!p) {
		syslog(LOG_ERR, "%s: out of memory", drv ? drv->name : "drm");
		exit(1);
	}
	return p;
}

struct drm_crtc *drm_add_crtc(void)
{
	if (ncrtcs == MAX_OUTPUTS)
		return NULL;
	struct drm_crtc *c = must_alloc(sizeof(*c));
	c->id = obj_add(DRM_MODE_OBJECT_CRTC, c);
	c->index = ncrtcs;
	c->primary.id = obj_add(DRM_MODE_OBJECT_PLANE, &c->primary);
	c->primary.type = DRM_PLANE_TYPE_PRIMARY;
	c->primary.home = c;
	return crtcs[ncrtcs++] = c;
}

struct drm_encoder *drm_add_encoder(uint32_t type, struct drm_crtc *crtc)
{
	if (nencoders == MAX_OUTPUTS)
		return NULL;
	struct drm_encoder *e = must_alloc(sizeof(*e));
	e->id = obj_add(DRM_MODE_OBJECT_ENCODER, e);
	e->type = type;
	e->crtc = crtc;
	return encoders[nencoders++] = e;
}

struct drm_connector *drm_add_connector(uint32_t type, struct drm_encoder *encoder)
{
	if (nconnectors == MAX_OUTPUTS)
		return NULL;
	struct drm_connector *c = must_alloc(sizeof(*c));
	c->id = obj_add(DRM_MODE_OBJECT_CONNECTOR, c);
	c->type = type;
	for (unsigned i = 0; i < nconnectors; i++)
		c->type_id += connectors[i]->type == type;
	c->type_id++;
	c->encoder = encoder;
	c->dpms = DRM_MODE_DPMS_ON;
	return connectors[nconnectors++] = c;
}

/* --------------------------------------------------------------- modes */

void drm_mode_make(struct drm_mode_modeinfo *m, uint32_t w, uint32_t h, uint32_t refresh)
{
	/*
	 * CVT's reduced blanking: 160 pixels of horizontal blanking (48 of
	 * front porch, 32 of sync); vertically 3 lines of front porch, a sync
	 * as long as the aspect ratio says, and at least 460 us of blanking.
	 */
	uint32_t vsync = w * 3 == h * 4 ? 4 : w * 9 == h * 16 ? 5 : w * 10 == h * 16 ? 6 : 10;
	uint64_t line_ns = (1000000000ull / refresh - 460000) / h;
	uint32_t vblank = 460000 / line_ns + 1;
	if (vblank < 3 + vsync + 6)
		vblank = 3 + vsync + 6;
	uint32_t htotal = w + 160, vtotal = h + vblank;
	uint64_t khz = (uint64_t)refresh * htotal * vtotal / 1000 / 250 * 250;

	*m = (struct drm_mode_modeinfo){
		.clock = khz,
		.hdisplay = w, .hsync_start = w + 48, .hsync_end = w + 80, .htotal = htotal,
		.vdisplay = h, .vsync_start = h + 3, .vsync_end = h + 3 + vsync, .vtotal = vtotal,
		.vrefresh = refresh,
		.flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_NVSYNC,
		.type = DRM_MODE_TYPE_DRIVER,
	};
	snprintf(m->name, sizeof(m->name), "%ux%u", w, h);
}

void drm_connector_modes(struct drm_connector *c, uint32_t w, uint32_t h)
{
	static const uint16_t usual[][2] = {
		{ 3840, 2160 }, { 2560, 1600 }, { 2560, 1440 }, { 1920, 1200 }, { 1920, 1080 },
		{ 1680, 1050 }, { 1600, 1200 }, { 1440, 900 }, { 1280, 1024 }, { 1280, 800 },
		{ 1280, 720 }, { 1024, 768 }, { 800, 600 }, { 640, 480 },
	};
	c->nmodes = 0;
	drm_mode_make(&c->modes[c->nmodes], w, h, 60);
	c->modes[c->nmodes++].type |= DRM_MODE_TYPE_PREFERRED;
	for (size_t i = 0; i < sizeof(usual) / sizeof(usual[0]) && c->nmodes < DRM_MAX_MODES; i++)
		if (usual[i][0] <= w && usual[i][1] <= h && (usual[i][0] != w || usual[i][1] != h))
			drm_mode_make(&c->modes[c->nmodes++], usual[i][0], usual[i][1], 60);
}

/* ---------------------------------------------------------- properties */

struct prop {
	uint32_t id, flags;
	const char *name;
	const struct drm_mode_property_enum *enums;
	unsigned nenums;
};

static const struct drm_mode_property_enum type_enums[] = {
	{ DRM_PLANE_TYPE_OVERLAY, "Overlay" }, { DRM_PLANE_TYPE_PRIMARY, "Primary" },
	{ DRM_PLANE_TYPE_CURSOR, "Cursor" },
};
static const struct drm_mode_property_enum dpms_enums[] = {
	{ DRM_MODE_DPMS_ON, "On" }, { DRM_MODE_DPMS_STANDBY, "Standby" },
	{ DRM_MODE_DPMS_SUSPEND, "Suspend" }, { DRM_MODE_DPMS_OFF, "Off" },
};
static struct prop prop_type = { 0, DRM_MODE_PROP_ENUM | DRM_MODE_PROP_IMMUTABLE, "type",
				 type_enums, 3 };
static struct prop prop_dpms = { 0, DRM_MODE_PROP_ENUM, "DPMS", dpms_enums, 4 };
static struct prop prop_edid = { 0, DRM_MODE_PROP_BLOB | DRM_MODE_PROP_IMMUTABLE, "EDID",
				 NULL, 0 };

/* A blob property's value: bytes, by an id. */
struct blob {
	size_t len;
	uint8_t data[];
};

int drm_connector_edid(struct drm_connector *c, const void *edid, size_t len)
{
	struct drm_edid e;
	if (edid && drm_edid_parse(edid, len, &e) < 0)
		return -EINVAL;
	struct blob *b = edid ? malloc(sizeof(*b) + len) : NULL;
	if (edid && !b)
		return -ENOMEM;
	if (c->edid_blob) {
		free(obj_find(c->edid_blob, DRM_MODE_OBJECT_BLOB));
		obj_remove(c->edid_blob);
		c->edid_blob = 0;
	}
	if (!edid)
		return 0;
	b->len = len;
	memcpy(b->data, edid, len);
	if (!(c->edid_blob = obj_add(DRM_MODE_OBJECT_BLOB, b))) {
		free(b);
		return -ENOMEM;
	}
	memcpy(c->modes, e.modes, e.nmodes * sizeof(e.modes[0]));
	c->nmodes = e.nmodes;
	c->mm_width = e.mm_width;
	c->mm_height = e.mm_height;
	return 0;
}

/* An object's properties and their values: how many (at most 4). */
static unsigned obj_props(uint32_t type, void *p, uint32_t ids[4], uint64_t values[4])
{
	if (type == DRM_MODE_OBJECT_PLANE) {
		ids[0] = prop_type.id;
		values[0] = ((struct drm_plane *)p)->type;
		return 1;
	}
	if (type == DRM_MODE_OBJECT_CONNECTOR) {
		struct drm_connector *c = p;
		ids[0] = prop_dpms.id;
		values[0] = c->dpms;
		if (!c->edid_blob)
			return 1;
		ids[1] = prop_edid.id;
		values[1] = c->edid_blob;
		return 2;
	}
	return 0;
}

/* ------------------------------------------------------------- clients */

/* What an open file of ours is (the first member of each kind). */
enum file_kind { FILE_CARD = 1, FILE_DMABUF };

struct drm_file {
	enum file_kind kind;            /* FILE_CARD (card0 or the render node) */
	struct drm_file *next;          /* (files: every open one) */
	bool root;                      /* opened by root */
	bool console;                   /* the console's (DRM_IOCTL_INIX_CONSOLE) */
	bool render;                    /* opened as the render node */
	void *priv;                     /* the driver's */
	struct drm_bo **bos;            /* by GEM handle - 1 */
	uint32_t nbos;
	bool universal_planes;
	char events[EVENTS_MAX];        /* unread, whole */
	size_t nevents;
	uint64_t reader;                /* a read waiting for events: its token (0: none) */
	size_t reader_max;
	struct watchers watchers;
};

static struct drm_file *files;
static struct drm_file *master;         /* the one that may set modes */
static uint64_t next_offset = 1ull << 32;       /* a buffer's for mmap: one 4 GiB each */

void drm_bo_put(struct drm_bo *bo)
{
	if (--bo->refs > 0)
		return;
	drv->bo_free(bo);
	free(bo);
}

struct drm_bo *drm_bo_lookup(struct drm_file *f, uint32_t handle)
{
	return handle && handle <= f->nbos ? f->bos[handle - 1] : NULL;
}

struct drm_bo *drm_bo_new(void)
{
	struct drm_bo *bo = calloc(1, sizeof(*bo));
	if (!bo)
		return NULL;
	bo->refs = 1;
	bo->memobj = -1;
	bo->offset = next_offset;
	next_offset += 1ull << 32;
	return bo;
}

void *drm_file_priv(struct drm_file *f)
{
	return f->priv;
}

void drm_file_set_priv(struct drm_file *f, void *priv)
{
	f->priv = priv;
}

uint32_t drm_bo_handle(struct drm_file *f, struct drm_bo *bo)
{
	uint32_t i;
	for (i = 0; i < f->nbos && f->bos[i]; i++)
		;
	if (i == f->nbos) {
		uint32_t n = f->nbos ? 2 * f->nbos : 16;
		struct drm_bo **b = realloc(f->bos, n * sizeof(*b));
		if (!b)
			return 0;
		memset(b + f->nbos, 0, (n - f->nbos) * sizeof(*b));
		f->bos = b;
		f->nbos = n;
	}
	if (drv->bo_open && drv->bo_open(f, bo) < 0)
		return 0;
	f->bos[i] = bo;
	return i + 1;
}

/* f's handle goes (its reference too). */
static void handle_drop(struct drm_file *f, uint32_t handle)
{
	struct drm_bo *bo = f->bos[handle - 1];
	f->bos[handle - 1] = NULL;
	if (drv->bo_close)
		drv->bo_close(f, bo);
	drm_bo_put(bo);
}

/* Queue an event for f to read, and wake whoever waits for one. */
static void event_add(struct drm_file *f, const void *ev, size_t len)
{
	if (f->nevents + len > sizeof(f->events))
		return;                 /* (a client that never reads loses the newest) */
	memcpy(f->events + f->nevents, ev, len);
	f->nevents += len;
	if (f->reader) {
		/* As many whole events as it has room for: as read below. */
		size_t n = 0;
		while (n < f->nevents) {
			const struct drm_event *e = (const void *)(f->events + n);
			if (n + e->length > f->reader_max)
				break;
			n += e->length;
		}
		struct ipc_msg m = { .w = { n }, .sbuf = f->events, .slen = n };
		if (n > 0 && ipc_reply(f->reader, &m) == 0) {
			memmove(f->events, f->events + n, f->nevents - n);
			f->nevents -= n;
		}
		f->reader = 0;
	}
	server_wake(&f->watchers, f->nevents ? EPOLLIN | EPOLLOUT : EPOLLOUT);
}

static void cursors_off(void);

/* An event for each of the console's clients. */
static void console_event(const void *ev, size_t len)
{
	for (struct drm_file *f = files; f; f = f->next)
		if (f->console)
			event_add(f, ev, len);
}

/* The master is m now (NULL: none); the console's clients hear when that is new. */
static void master_is(struct drm_file *m)
{
	bool was = master != NULL;
	if (m != master)
		cursors_off();          /* (the next master shows its own) */
	master = m;
	if (was != (m != NULL)) {
		struct drm_inix_event_master ev = { { DRM_INIX_EVENT_MASTER, sizeof(ev) }, m != NULL, 0 };
		console_event(&ev, sizeof(ev));
	}
}

void drm_hotplug(void)
{
	struct drm_event ev = { DRM_INIX_EVENT_HOTPLUG, sizeof(ev) };
	console_event(&ev, sizeof(ev));
}

/* ------------------------------------------------------ vertical blanks */

/*
 * Each CRTC counts its vertical blanks while it is on.  A driver whose
 * device interrupts at each calls drm_vblank; for the others they are
 * the mode's, kept by the clock: the first when the mode is set, then
 * one every frame (the mode's pixels, blanking too, at its clock).
 *
 * What waits for one is done at the first blank at or after the
 * sequence it waits for: a page flip's completion (and its event),
 * WAIT_VBLANK's and QUEUE_SEQUENCE's events, and a blocking WAIT_VBLANK
 * (put aside, SERVER_DEFER, and answered then).  For blanks kept by the
 * clock, a thread sleeps until the next one anything waits for, and has
 * notify (d_notify) see to it, with the requests.
 */
enum wait_kind {
	WAIT_FLIP,              /* a page flip, done (an event if it asked) */
	WAIT_EVENT,             /* WAIT_VBLANK with _DRM_VBLANK_EVENT */
	WAIT_SEQUENCE,          /* CRTC_QUEUE_SEQUENCE */
	WAIT_BLOCK,             /* WAIT_VBLANK without: the request put aside */
};

struct vwait {
	struct vwait *next;
	enum wait_kind kind;
	struct drm_file *file;
	uint64_t seq;                   /* done at this blank */
	uint64_t user_data;             /* (an event's) */
	bool event;                     /* WAIT_FLIP: the client asked for one */
	uint64_t token;                 /* WAIT_BLOCK: the request's */
	uint32_t type;                  /* ... its type, for the answer */
};

/* A CRTC's own state, beside the driver's view of it (struct drm_crtc). */
struct crtc_state {
	uint64_t seq, ns;               /* the last blank: its number and time */
	uint64_t base_seq, epoch;       /* by the clock: blank base_seq came at epoch, */
	uint64_t period;                /* ... and one every period ns */
	struct vwait *waits;
	bool flip_pending;
	struct vwait *later;            /* a flip the driver shows later (DRM_FLIP_LATER) */
	struct drm_bo *cursor_bo;       /* the cursor shown (a reference), or NULL */
	int32_t cursor_x, cursor_y;
};

static struct crtc_state cstate[MAX_OUTPUTS];

static struct crtc_state *state(struct drm_crtc *c)
{
	return &cstate[c->index];
}

/* The blanks kept by the clock: where they are now. */
static void vblank_update(struct drm_crtc *c)
{
	struct crtc_state *s = state(c);
	if (drv->vblank_irq || !c->active)
		return;
	uint64_t n = (sys_clock() - s->epoch) / s->period;
	s->seq = s->base_seq + n;
	s->ns = s->epoch + n * s->period;
}

/* The mode was set: blanks from now, at its rate (the count goes on). */
static void vblank_start(struct drm_crtc *c)
{
	struct crtc_state *s = state(c);
	const struct drm_mode_modeinfo *m = &c->mode;
	uint64_t frame = (uint64_t)m->htotal * m->vtotal;
	s->period = m->clock && frame ? frame * 1000000 / m->clock : 16666667;
	if (drv->vblank_irq)
		return;
	vblank_update(c);               /* (if it was on: where its count is) */
	s->base_seq = s->seq + 1;
	s->epoch = sys_clock();
	s->seq = s->base_seq;
	s->ns = s->epoch;
}

/* The thread that sleeps until the next blank something waits for. */
static int tick_ep = -1;
static uint64_t tick_at;                /* when it is to call notify (0: never; atomic) */

static void ticker(void *arg)
{
	(void)arg;
	for (;;) {
		uint64_t at = __atomic_load_n(&tick_at, __ATOMIC_ACQUIRE);
		struct ipc_msg m = { 0 };
		long r = at ? ipc_recv_until(tick_ep, at, &m) : ipc_recv(tick_ep, &m);
		if (r == -ETIMEDOUT &&
		    __atomic_compare_exchange_n(&tick_at, &at, 0, false, __ATOMIC_ACQ_REL,
						__ATOMIC_ACQUIRE))
			drm_notify();
		/* (Notified: tick_at changed, look again.) */
	}
}

/* Have notify called at ns, or before. */
static void tick_arm(uint64_t ns)
{
	if (tick_ep < 0) {
		if ((tick_ep = sys_endpoint_create()) < 0 || thread_create(ticker, NULL, 16384) < 0) {
			syslog(LOG_ERR, "%s: no thread for vertical blanks", drv->name);
			exit(1);
		}
	}
	uint64_t at = __atomic_load_n(&tick_at, __ATOMIC_ACQUIRE);
	if (at && at <= ns)
		return;
	__atomic_store_n(&tick_at, ns, __ATOMIC_RELEASE);
	ipc_notify(tick_ep, 1);
}

static void vblank_event(struct drm_file *f, uint32_t type, uint64_t user_data,
			 struct drm_crtc *c)
{
	struct crtc_state *s = state(c);
	struct drm_event_vblank ev = {
		.base = { type, sizeof(ev) },
		.user_data = user_data,
		.tv_sec = s->ns / 1000000000, .tv_usec = s->ns % 1000000000 / 1000,
		.sequence = (uint32_t)s->seq,
		.crtc_id = c->id,
	};
	event_add(f, &ev, sizeof(ev));
}

/* What w waited for has come (or the CRTC went off: as good as). */
static void wait_done(struct drm_crtc *c, struct vwait *w)
{
	struct crtc_state *s = state(c);
	switch (w->kind) {
	case WAIT_FLIP:
		s->flip_pending = false;
		if (w->event)
			vblank_event(w->file, DRM_EVENT_FLIP_COMPLETE, w->user_data, c);
		break;
	case WAIT_EVENT:
		vblank_event(w->file, DRM_EVENT_VBLANK, w->user_data, c);
		break;
	case WAIT_SEQUENCE: {
		struct drm_event_crtc_sequence ev = {
			.base = { DRM_EVENT_CRTC_SEQUENCE, sizeof(ev) },
			.user_data = w->user_data, .time_ns = s->ns, .sequence = s->seq,
		};
		event_add(w->file, &ev, sizeof(ev));
		break;
	}
	case WAIT_BLOCK: {
		union drm_wait_vblank r = { .reply = {
			.type = w->type, .sequence = (uint32_t)s->seq,
			.tval_sec = s->ns / 1000000000, .tval_usec = s->ns % 1000000000 / 1000,
		} };
		server_reply(w->token, 0, &r, sizeof(r));   /* (a caller gone: dropped) */
		break;
	}
	}
	free(w);
}

/* Do what waited for blanks that came; have the clock's next one seen to. */
static void vblank_run(struct drm_crtc *c, bool all)
{
	struct crtc_state *s = state(c);
	vblank_update(c);
	uint64_t next = UINT64_MAX;
	for (struct vwait **p = &s->waits; *p; ) {
		struct vwait *w = *p;
		if (all || w->seq <= s->seq) {
			*p = w->next;
			wait_done(c, w);
			continue;
		}
		if (w->seq < next)
			next = w->seq;
		p = &w->next;
	}
	if (next != UINT64_MAX && !drv->vblank_irq)
		tick_arm(s->epoch + (next - s->base_seq) * s->period);
}

/* Wait for blank seq on c (seen to at once if it has come). */
static int vblank_wait(struct drm_crtc *c, struct vwait *tmpl)
{
	struct vwait *w = malloc(sizeof(*w));
	if (!w)
		return -ENOMEM;
	*w = *tmpl;
	w->next = state(c)->waits;
	state(c)->waits = w;
	vblank_run(c, false);
	return 0;
}

void drm_vblank(struct drm_crtc *c, uint64_t ns)
{
	struct crtc_state *s = state(c);
	s->seq++;
	s->ns = ns;
	vblank_run(c, false);
}

/*
 * The flip the driver put off (DRM_FLIP_LATER) is shown: it is done
 * at the next blank, as any (an async one at once).
 */
void drm_flip_shown(struct drm_crtc *c)
{
	struct crtc_state *s = state(c);
	struct vwait *w = s->later;
	if (!w)
		return;                 /* (its client went, or it was cancelled) */
	s->later = NULL;
	if (w->seq) {
		vblank_update(c);
		w->seq = s->seq + 1;
	}
	w->next = s->waits;
	s->waits = w;
	vblank_run(c, false);
}

/* The flip the driver put off is not to be shown (it shows another): as good as done. */
static void flip_cancel(struct drm_crtc *c)
{
	struct vwait *w = state(c)->later;
	if (w) {
		state(c)->later = NULL;
		wait_done(c, w);
	}
}

/* All the CRTCs' (notify: the clock's thread woke us). */
static void vblank_run_all(void)
{
	for (unsigned i = 0; i < ncrtcs; i++)
		if (cstate[i].waits)
			vblank_run(crtcs[i], false);
}

/* f went: what it waited for is dropped (no events; a waiter is told). */
static void vblank_forget(struct drm_file *f)
{
	for (unsigned i = 0; i < ncrtcs; i++) {
		if (cstate[i].later && cstate[i].later->file == f) {
			free(cstate[i].later);
			cstate[i].later = NULL;
			cstate[i].flip_pending = false;
		}
		for (struct vwait **p = &cstate[i].waits; *p; ) {
			struct vwait *w = *p;
			if (w->file != f) {
				p = &w->next;
				continue;
			}
			if (w->kind == WAIT_FLIP)
				cstate[i].flip_pending = false;
			if (w->kind == WAIT_BLOCK)
				server_reply(w->token, -EBADF, NULL, 0);
			*p = w->next;
			free(w);
		}
	}
}

/* ------------------------------------------------------------- cursors */

/* Show bo (NULL: nothing) as c's cursor, keeping a reference to it. */
static int cursor_show(struct drm_crtc *c, struct drm_bo *bo, uint32_t w, uint32_t h,
		       int32_t hot_x, int32_t hot_y)
{
	struct crtc_state *s = state(c);
	if (!bo && !s->cursor_bo)
		return 0;
	int err = drv->cursor_set(c, bo, w, h, hot_x, hot_y);
	if (err)
		return err;
	if (bo)
		bo->refs++;
	if (s->cursor_bo)
		drm_bo_put(s->cursor_bo);
	s->cursor_bo = bo;
	c->cursor.crtc = bo ? c : NULL;
	return 0;
}

static void cursors_off(void)
{
	for (unsigned i = 0; i < ncrtcs; i++)
		cursor_show(crtcs[i], NULL, 0, 0, 0, 0);
}

/* ------------------------------------------------------- framebuffers */

/* Show nothing on crtc. */
static void crtc_off(struct drm_crtc *c)
{
	flip_cancel(c);
	vblank_run(c, true);            /* (what waits for blanks is done: there are none) */
	cursor_show(c, NULL, 0, 0, 0, 0);
	if (!c->active && !c->primary.fb)
		return;
	drv->set_crtc(c, NULL, 0, 0, NULL, NULL);
	c->active = false;
	c->primary.fb = NULL;
	c->primary.crtc = NULL;
	c->connector = NULL;
}

/* Take fb away (from wherever it is shown, too). */
static void fb_remove(struct drm_fb *fb)
{
	for (unsigned i = 0; i < ncrtcs; i++)
		if (crtcs[i]->primary.fb == fb)
			crtc_off(crtcs[i]);
	if (drv->fb_free)
		drv->fb_free(fb);
	obj_remove(fb->id);
	drm_bo_put(fb->bo);
	free(fb);
}

static bool format_ok(uint32_t format)
{
	return format == DRM_FORMAT_XRGB8888 || format == DRM_FORMAT_ARGB8888;
}

/* A framebuffer of f's buffer handle: its id in *id, or -errno. */
static int fb_add(struct drm_file *f, uint32_t handle, uint32_t w, uint32_t h, uint32_t format,
		  uint32_t pitch, uint32_t offset, uint32_t *id)
{
	struct drm_bo *bo = drm_bo_lookup(f, handle);
	if (!bo)
		return -ENOENT;
	if (!format_ok(format))
		return -EINVAL;
	if (!w || !h || w > drv->max_width || h > drv->max_height || pitch < w * 4 ||
	    (uint64_t)offset + (uint64_t)pitch * (h - 1) + w * 4 > bo->size)
		return -EINVAL;
	struct drm_fb *fb = calloc(1, sizeof(*fb));
	if (!fb)
		return -ENOMEM;
	*fb = (struct drm_fb){ .owner = f, .bo = bo, .width = w, .height = h, .format = format,
			       .pitch = pitch, .offset = offset };
	int err = drv->fb_create ? drv->fb_create(fb) : 0;
	if (err) {
		free(fb);
		return err;
	}
	if (!(fb->id = obj_add(DRM_MODE_OBJECT_FB, fb))) {
		if (drv->fb_free)
			drv->fb_free(fb);
		free(fb);
		return -ENOMEM;
	}
	bo->refs++;
	*id = fb->id;
	return 0;
}

/* ------------------------------------------------------------ requests */

void drm_req_put(struct drm_req *io, unsigned i, const void *elems, size_t n)
{
	size_t room = (size_t)io->len[i] < n ? (size_t)io->len[i] : n;
	memcpy(io->out[i], elems, room * io->d->a[i].size);
	drm_ipc_set_count(io->d, i, io->arg, n);
}

static void put_string(struct drm_req *io, unsigned i, const char *s)
{
	drm_req_put(io, i, s, strlen(s));
}

static long version(struct drm_req *io)
{
	struct drm_version *v = io->arg;
	v->version_major = drv->major;
	v->version_minor = drv->minor;
	v->version_patchlevel = drv->patchlevel;
	put_string(io, 0, drv->name);
	put_string(io, 1, drv->date);
	put_string(io, 2, drv->desc);
	return 0;
}

static long get_unique(struct drm_req *io)
{
	put_string(io, 0, "");
	return 0;
}

static long get_magic(struct drm_req *io)
{
	((struct drm_auth *)io->arg)->magic = 1;        /* (every client may render) */
	return 0;
}

static long auth_magic(struct drm_req *io)
{
	return 0;
}

static long get_cap(struct drm_req *io)
{
	struct drm_get_cap *c = io->arg;
	switch (c->capability) {
	case DRM_CAP_DUMB_BUFFER:
	case DRM_CAP_TIMESTAMP_MONOTONIC:
	case DRM_CAP_CRTC_IN_VBLANK_EVENT:
		c->value = 1;
		return 0;
	case DRM_CAP_DUMB_PREFERRED_DEPTH:
		c->value = 24;
		return 0;
	case DRM_CAP_PRIME:
		c->value = DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT;
		return 0;
	case DRM_CAP_VBLANK_HIGH_CRTC:
		c->value = 1;
		return 0;
	case DRM_CAP_CURSOR_WIDTH:
		c->value = drv->cursor_width ? drv->cursor_width : 64;  /* (Linux's default) */
		return 0;
	case DRM_CAP_CURSOR_HEIGHT:
		c->value = drv->cursor_height ? drv->cursor_height : 64;
		return 0;
	case DRM_CAP_DUMB_PREFER_SHADOW:
	case DRM_CAP_ASYNC_PAGE_FLIP:
	case DRM_CAP_ADDFB2_MODIFIERS:
	case DRM_CAP_PAGE_FLIP_TARGET:
	case DRM_CAP_SYNCOBJ:
	case DRM_CAP_SYNCOBJ_TIMELINE:
		c->value = 0;
		return 0;
	default:
		return -EINVAL;
	}
}

static long set_client_cap(struct drm_req *io)
{
	struct drm_set_client_cap *c = io->arg;
	switch (c->capability) {
	case DRM_CLIENT_CAP_UNIVERSAL_PLANES:
		if (c->value > 1)
			return -EINVAL;
		io->file->universal_planes = c->value;
		return 0;
	case DRM_CLIENT_CAP_STEREO_3D:
	case DRM_CLIENT_CAP_ASPECT_RATIO:
		return c->value > 1 ? -EINVAL : 0;
	case DRM_CLIENT_CAP_ATOMIC:
		return -EOPNOTSUPP;     /* (not yet: programs fall back to the legacy requests) */
	default:
		return -EINVAL;
	}
}

static long set_master(struct drm_req *io)
{
	if (io->file->console)
		return -EINVAL;         /* (it never is: it draws when nobody is) */
	if (master && master != io->file)
		return -EBUSY;
	master_is(io->file);
	return 0;
}

static long drop_master(struct drm_req *io)
{
	if (master != io->file)
		return -EINVAL;
	master_is(NULL);
	return 0;
}

/* The console's client, opened by root: never the master (<inix/drm.h>). */
static long inix_console(struct drm_req *io)
{
	if (!io->file->root)
		return -EACCES;
	if (master == io->file)
		master_is(NULL);        /* (before it hears of masters) */
	io->file->console = true;
	if (master) {
		struct drm_inix_event_master ev = { { DRM_INIX_EVENT_MASTER, sizeof(ev) }, 1, 0 };
		event_add(io->file, &ev, sizeof(ev));      /* (one came first) */
	}
	return 0;
}

static long inix_pciinfo(struct drm_req *io)
{
	if (!drv->pci)
		return -ENODEV;
	*(struct drm_inix_pciinfo *)io->arg = *drv->pci;
	return 0;
}

/* (Root and the master may set it: a user's session's is its master, its desktop.) */
static long inix_backlight(struct drm_req *io)
{
	struct drm_inix_backlight *r = io->arg;
	struct drm_connector *c = obj_find(r->connector_id, DRM_MODE_OBJECT_CONNECTOR);
	if (!c)
		return -ENOENT;
	if (!drv->backlight)
		return -ENODEV;
	if (r->set > 1)
		return -EINVAL;
	if (r->set && !io->file->root && io->file != master)
		return -EACCES;
	return drv->backlight(c, r->set, &r->level, &r->max);
}

static long gem_close(struct drm_req *io)
{
	uint32_t handle = ((struct drm_gem_close *)io->arg)->handle;
	struct drm_bo *bo = drm_bo_lookup(io->file, handle);
	if (!bo)
		return -EINVAL;
	handle_drop(io->file, handle);
	return 0;
}

static long get_resources(struct drm_req *io)
{
	struct drm_mode_card_res *r = io->arg;
	uint32_t ids[MAX_OUTPUTS];
	unsigned n = 0;

	/* The framebuffers are the caller's own. */
	for (uint32_t i = 0; i < nobjs; i++) {
		struct drm_fb *fb = objs[i].p;
		if (objs[i].type == DRM_MODE_OBJECT_FB && fb->owner == io->file) {
			if ((long)n < io->len[0])
				((uint32_t *)io->out[0])[n] = fb->id;
			n++;
		}
	}
	drm_ipc_set_count(io->d, 0, r, n);
	for (n = 0; n < ncrtcs; n++)
		ids[n] = crtcs[n]->id;
	drm_req_put(io, 1, ids, n);
	for (n = 0; n < nconnectors; n++)
		ids[n] = connectors[n]->id;
	drm_req_put(io, 2, ids, n);
	for (n = 0; n < nencoders; n++)
		ids[n] = encoders[n]->id;
	drm_req_put(io, 3, ids, n);
	r->min_width = r->min_height = 1;
	r->max_width = drv->max_width;
	r->max_height = drv->max_height;
	return 0;
}

static long get_crtc(struct drm_req *io)
{
	struct drm_mode_crtc *r = io->arg;
	struct drm_crtc *c = obj_find(r->crtc_id, DRM_MODE_OBJECT_CRTC);
	if (!c)
		return -ENOENT;
	r->fb_id = c->primary.fb ? c->primary.fb->id : 0;
	r->x = c->x;
	r->y = c->y;
	r->gamma_size = 0;
	r->mode_valid = c->active;
	r->mode = c->active ? c->mode : (struct drm_mode_modeinfo){ 0 };
	r->count_connectors = 0;
	return 0;
}

static long set_crtc(struct drm_req *io)
{
	struct drm_mode_crtc *r = io->arg;
	struct drm_crtc *c = obj_find(r->crtc_id, DRM_MODE_OBJECT_CRTC);
	if (!c)
		return -ENOENT;
	if (!r->mode_valid) {
		crtc_off(c);
		return 0;
	}
	/* fb_id -1: the one it shows now. */
	struct drm_fb *fb = r->fb_id == (uint32_t)-1 ? c->primary.fb :
			    obj_find(r->fb_id, DRM_MODE_OBJECT_FB);
	if (!fb)
		return -ENOENT;
	if (io->len[0] < 1)
		return -EINVAL;
	struct drm_connector *conn = obj_find(((const uint32_t *)io->in[0])[0],
					      DRM_MODE_OBJECT_CONNECTOR);
	if (!conn || !conn->encoder || conn->encoder->crtc != c)
		return -EINVAL;
	const struct drm_mode_modeinfo *m = &r->mode;
	if (!m->hdisplay || !m->vdisplay || r->x + m->hdisplay > fb->width ||
	    r->y + m->vdisplay > fb->height)
		return -ENOSPC;
	int err = drv->set_crtc(c, fb, r->x, r->y, m, conn);
	if (err)
		return err;
	flip_cancel(c);
	bool restart = !c->active || memcmp(&c->mode, m, sizeof(*m)) != 0;
	c->active = true;
	c->mode = *m;
	if (restart) {
		vblank_start(c);
		vblank_run(c, false);
	}
	c->x = r->x;
	c->y = r->y;
	c->connector = conn;
	c->primary.fb = fb;
	c->primary.crtc = c;
	return 0;
}

static long get_encoder(struct drm_req *io)
{
	struct drm_mode_get_encoder *r = io->arg;
	struct drm_encoder *e = obj_find(r->encoder_id, DRM_MODE_OBJECT_ENCODER);
	if (!e)
		return -ENOENT;
	r->encoder_type = e->type;
	r->crtc_id = e->crtc && e->crtc->active ? e->crtc->id : 0;
	r->possible_crtcs = e->crtc ? 1u << e->crtc->index : 0;
	r->possible_clones = 0;
	return 0;
}

/* Of c's modes, the one its user chose (the highest rate, if not said): -1 if none. */
static int user_mode(const struct drm_connector *c)
{
	int best = -1;
	for (unsigned i = 0; c->user_w && i < c->nmodes; i++) {
		const struct drm_mode_modeinfo *m = &c->modes[i];
		if (m->hdisplay != c->user_w || m->vdisplay != c->user_h ||
		    (c->user_hz && m->vrefresh != c->user_hz))
			continue;
		if (best < 0 || m->vrefresh > c->modes[best].vrefresh)
			best = i;
	}
	return best;
}

static long inix_user_mode(struct drm_req *io)
{
	const struct drm_inix_user_mode *r = io->arg;
	struct drm_connector *c = obj_find(r->connector_id, DRM_MODE_OBJECT_CONNECTOR);
	if (!c)
		return -ENOENT;
	if (!io->file->root)
		return -EACCES;
	uint32_t w = c->user_w, h = c->user_h, hz = c->user_hz;
	c->user_w = r->width;
	c->user_h = r->width ? r->height : 0;
	c->user_hz = r->width ? r->refresh : 0;
	if (c->user_w && c->connected && user_mode(c) < 0) {
		c->user_w = w, c->user_h = h, c->user_hz = hz;
		return -EINVAL;
	}
	drm_hotplug();                  /* (the console takes it) */
	return 0;
}

static long get_connector(struct drm_req *io)
{
	struct drm_mode_get_connector *r = io->arg;
	struct drm_connector *c = obj_find(r->connector_id, DRM_MODE_OBJECT_CONNECTOR);
	uint32_t ids[4];
	uint64_t values[4];

	if (!c)
		return -ENOENT;
	if (r->count_modes == 0 && drv->detect)
		drv->detect();          /* (asking how many modes: look again, as Linux does) */
	uint32_t enc = c->encoder ? c->encoder->id : 0;
	drm_req_put(io, 0, &enc, enc ? 1 : 0);
	static struct drm_mode_modeinfo modes[DRM_MAX_MODES];
	memcpy(modes, c->modes, c->nmodes * sizeof(modes[0]));
	int u = user_mode(c);
	for (unsigned i = 0; i < c->nmodes; i++)
		modes[i].type = (modes[i].type & ~DRM_MODE_TYPE_USERDEF) |
				((int)i == u ? DRM_MODE_TYPE_USERDEF : 0);
	drm_req_put(io, 1, modes, c->connected ? c->nmodes : 0);
	unsigned n = obj_props(DRM_MODE_OBJECT_CONNECTOR, c, ids, values);
	drm_req_put(io, 2, ids, n);
	drm_req_put(io, 3, values, n);
	r->encoder_id = c->encoder && c->encoder->crtc && c->encoder->crtc->active ? enc : 0;
	r->connector_type = c->type;
	r->connector_type_id = c->type_id;
	r->connection = c->connected ? 1 : 2;   /* (connected, disconnected) */
	r->mm_width = c->mm_width;
	r->mm_height = c->mm_height;
	r->subpixel = 0;                        /* (unknown, as Linux says it) */
	return 0;
}

static struct prop *prop_find(uint32_t id)
{
	return obj_find(id, DRM_MODE_OBJECT_PROPERTY);
}

static long get_property(struct drm_req *io)
{
	struct drm_mode_get_property *r = io->arg;
	struct prop *p = prop_find(r->prop_id);
	uint64_t values[8];

	if (!p)
		return -ENOENT;
	r->flags = p->flags;
	snprintf(r->name, sizeof(r->name), "%s", p->name);
	for (unsigned i = 0; i < p->nenums; i++)
		values[i] = p->enums[i].value;
	drm_req_put(io, 0, values, p->nenums);
	drm_req_put(io, 1, p->enums, p->nenums);
	return 0;
}

static long get_blob(struct drm_req *io)
{
	struct drm_mode_get_blob *r = io->arg;
	struct blob *b = obj_find(r->blob_id, DRM_MODE_OBJECT_BLOB);
	if (!b)
		return -ENOENT;
	drm_req_put(io, 0, b->data, b->len);
	return 0;
}

/* Set a property of an object: only a connector's DPMS can be. */
static int set_prop(uint32_t obj, uint32_t type, uint32_t prop, uint64_t value)
{
	struct drm_connector *c = obj_find(obj, DRM_MODE_OBJECT_CONNECTOR);
	if (!c || (type != DRM_MODE_OBJECT_ANY && type != DRM_MODE_OBJECT_CONNECTOR))
		return -ENOENT;
	if (prop != prop_dpms.id || value > DRM_MODE_DPMS_OFF)
		return -EINVAL;
	c->dpms = value;                /* (kept: a virtual display has no power to save) */
	return 0;
}

static long set_property(struct drm_req *io)
{
	struct drm_mode_connector_set_property *r = io->arg;
	return set_prop(r->connector_id, DRM_MODE_OBJECT_CONNECTOR, r->prop_id, r->value);
}

static long obj_set_property(struct drm_req *io)
{
	struct drm_mode_obj_set_property *r = io->arg;
	return set_prop(r->obj_id, r->obj_type, r->prop_id, r->value);
}

static long obj_get_properties(struct drm_req *io)
{
	struct drm_mode_obj_get_properties *r = io->arg;
	uint32_t ids[4];
	uint64_t values[4];
	void *p = obj_find(r->obj_id, r->obj_type);
	if (!p)
		return -ENOENT;
	unsigned n = obj_props(r->obj_type, p, ids, values);
	drm_req_put(io, 0, ids, n);
	drm_req_put(io, 1, values, n);
	return 0;
}

static long get_plane_resources(struct drm_req *io)
{
	uint32_t ids[2 * MAX_OUTPUTS];
	unsigned n = 0;
	/* (Without universal planes: only overlays, of which there are none.) */
	for (unsigned i = 0; i < ncrtcs && io->file->universal_planes; i++) {
		ids[n++] = crtcs[i]->primary.id;
		if (crtcs[i]->cursor.id)
			ids[n++] = crtcs[i]->cursor.id;
	}
	drm_req_put(io, 0, ids, n);
	return 0;
}

static long get_plane(struct drm_req *io)
{
	static const uint32_t formats[] = { DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB8888 };
	struct drm_mode_get_plane *r = io->arg;
	struct drm_plane *p = obj_find(r->plane_id, DRM_MODE_OBJECT_PLANE);
	if (!p)
		return -ENOENT;
	r->crtc_id = p->crtc ? p->crtc->id : 0;
	r->fb_id = p->fb ? p->fb->id : 0;
	r->possible_crtcs = 1u << p->home->index;
	r->gamma_size = 0;
	/* (A cursor is ARGB8888 only.) */
	drm_req_put(io, 0, formats, p->type == DRM_PLANE_TYPE_CURSOR ? 1 : 2);
	return 0;
}

static long create_dumb(struct drm_req *io)
{
	struct drm_mode_create_dumb *r = io->arg;
	if (!r->width || !r->height || r->bpp != 32 || r->flags ||
	    r->width > drv->max_width || r->height > drv->max_height)
		return -EINVAL;
	struct drm_bo *bo = drm_bo_new();
	if (!bo)
		return -ENOMEM;
	bo->width = r->width;
	bo->height = r->height;
	bo->bpp = r->bpp;
	int err = drv->dumb_create(bo);
	if (err) {
		free(bo);
		return err;
	}
	if (!(r->handle = drm_bo_handle(io->file, bo))) {
		drm_bo_put(bo);
		return -ENOMEM;
	}
	r->pitch = bo->pitch;
	r->size = bo->size;
	return 0;
}

static long map_dumb(struct drm_req *io)
{
	struct drm_mode_map_dumb *r = io->arg;
	struct drm_bo *bo = drm_bo_lookup(io->file, r->handle);
	if (!bo)
		return -ENOENT;
	r->offset = bo->offset;
	return 0;
}

/* The directory, card0 and the render node, with Linux's device numbers (major 226). */
struct fs_node {
	const char *name;
	uint32_t ino, minor;
	bool dir, render;
};

static struct fs_node root = { "", 1, 0, true, false }, card = { "card0", 2, 0, false, false },
		      render = { "renderD128", 3, 128, false, true },
		      dmabuf_node = { "", 4, 0, false, false };      /* (a dma-buf's: at no path) */

/* ------------------------------------------------------------- PRIME */

/*
 * A buffer as a file, a dma-buf (Linux's): an open file of ours, whose
 * holder may map the buffer, or give the file to another client, which
 * takes a handle of the buffer with it (FD_TO_HANDLE): the file, a
 * handle to us, comes back with the request, and its badge says which
 * it is (fs_device_state).  It holds a reference to the buffer.
 */
struct dmabuf {
	enum file_kind kind;            /* FILE_DMABUF */
	struct drm_bo *bo;
	off_t pos;                      /* (lseek: its size is found with SEEK_END) */
};


static long prime_handle_to_fd(struct drm_req *io)
{
	struct drm_prime_handle *p = io->arg;
	struct drm_bo *bo = drm_bo_lookup(io->file, p->handle);
	if (!bo)
		return -ENOENT;
	if (p->flags & ~(DRM_CLOEXEC | DRM_RDWR))
		return -EINVAL;
	struct dmabuf *d = calloc(1, sizeof(*d));
	if (!d)
		return -ENOMEM;
	*d = (struct dmabuf){ FILE_DMABUF, bo, 0 };
	int h = fs_device_file(&dmabuf_node, p->flags & DRM_RDWR ? O_RDWR : O_RDONLY, d);
	if (h < 0) {
		free(d);
		return h;
	}
	bo->refs++;
	io->reply_handle = h;           /* (the C library makes it p->fd) */
	return 0;
}

static long prime_fd_to_handle(struct drm_req *io)
{
	struct drm_prime_handle *p = io->arg;
	struct dmabuf *d = io->handle >= 0 ? fs_device_state(io->handle) : NULL;
	if (!d || d->kind != FILE_DMABUF)
		return -EBADF;
	/* One handle a buffer, in each client, as on Linux (so it is freed once). */
	for (uint32_t i = 0; i < io->file->nbos; i++)
		if (io->file->bos[i] == d->bo) {
			p->handle = i + 1;
			return 0;
		}
	d->bo->refs++;
	if (!(p->handle = drm_bo_handle(io->file, d->bo))) {
		drm_bo_put(d->bo);
		return -ENOMEM;
	}
	return 0;
}

static long dmabuf_request(struct dmabuf *d, struct ipc_msg *req, struct ipc_msg *reply)
{
	struct drm_bo *bo = d->bo;
	switch (IPC_LABEL(req->tag)) {
	case FILE_MAP: {
		uint64_t off = req->w[0], len = req->w[1];
		if (off >= bo->size || len > bo->size - off)
			return -EINVAL;
		int h = sys_handle_dup(bo->memobj, req->w[2] & PROT_WRITE ? 0 : MEMOBJ_RDONLY);
		if (h < 0)
			return h;
		reply->tag = IPC_TAG_HANDLE;
		reply->w[1] = off;
		reply->w[3] = h;
		return 0;
	}
	case FILE_SEEK: {
		off_t base = req->w[1] == SEEK_SET ? 0 : req->w[1] == SEEK_CUR ? d->pos :
			     req->w[1] == SEEK_END ? (off_t)bo->size : -1;
		off_t to = base + (off_t)req->w[0];
		if (base < 0 || to < 0)
			return -EINVAL;
		return d->pos = to;
	}
	case FILE_IOCTL:
		/* The CPU's access begins or ends: nothing to do, the memory is coherent. */
		return req->w[0] == DMA_BUF_IOCTL_SYNC ? 0 : -ENOTTY;
	case FILE_POLL:
		return req->w[0] & (EPOLLIN | EPOLLOUT);       /* (never busy: no fences) */
	case FILE_READ:
	case FILE_WRITE:
		return -EINVAL;
	default:
		return FS_UNHANDLED;
	}
}

static long destroy_dumb(struct drm_req *io)
{
	struct drm_gem_close c = { .handle = ((struct drm_mode_destroy_dumb *)io->arg)->handle };
	struct drm_req close = { .file = io->file, .arg = &c };
	return gem_close(&close);
}

/* Legacy framebuffers say bpp and depth for the format. */
static long add_fb(struct drm_req *io)
{
	struct drm_mode_fb_cmd *r = io->arg;
	uint32_t format = r->bpp == 32 && r->depth == 24 ? DRM_FORMAT_XRGB8888 :
			  r->bpp == 32 && r->depth == 32 ? DRM_FORMAT_ARGB8888 : 0;
	return fb_add(io->file, r->handle, r->width, r->height, format, r->pitch, 0, &r->fb_id);
}

static long add_fb2(struct drm_req *io)
{
	struct drm_mode_fb_cmd2 *r = io->arg;
	if ((r->flags & ~DRM_MODE_FB_MODIFIERS) ||
	    ((r->flags & DRM_MODE_FB_MODIFIERS) && r->modifier[0] != DRM_FORMAT_MOD_LINEAR))
		return -EINVAL;
	for (int i = 1; i < 4; i++)
		if (r->handles[i])
			return -EINVAL;         /* (formats of one plane only) */
	return fb_add(io->file, r->handles[0], r->width, r->height, r->pixel_format, r->pitches[0],
		      r->offsets[0], &r->fb_id);
}

static long rm_fb(struct drm_req *io)
{
	struct drm_fb *fb = obj_find(*(uint32_t *)io->arg, DRM_MODE_OBJECT_FB);
	if (!fb || fb->owner != io->file)
		return -ENOENT;
	fb_remove(fb);
	return 0;
}

static long get_fb(struct drm_req *io)
{
	struct drm_mode_fb_cmd *r = io->arg;
	struct drm_fb *fb = obj_find(r->fb_id, DRM_MODE_OBJECT_FB);
	if (!fb)
		return -ENOENT;
	r->width = fb->width;
	r->height = fb->height;
	r->pitch = fb->pitch;
	r->bpp = 32;
	r->depth = fb->format == DRM_FORMAT_ARGB8888 ? 32 : 24;
	r->handle = 0;                  /* (no handle to another's buffer) */
	return 0;
}

static long dirty_fb(struct drm_req *io)
{
	struct drm_mode_fb_dirty_cmd *r = io->arg;
	struct drm_fb *fb = obj_find(r->fb_id, DRM_MODE_OBJECT_FB);
	if (!fb)
		return -ENOENT;
	return drv->dirty(fb, io->in[0], io->len[0]);
}

static long page_flip(struct drm_req *io)
{
	struct drm_mode_crtc_page_flip *r = io->arg;
	struct drm_crtc *c = obj_find(r->crtc_id, DRM_MODE_OBJECT_CRTC);
	struct drm_fb *fb = obj_find(r->fb_id, DRM_MODE_OBJECT_FB);
	if (!c || !fb)
		return -ENOENT;
	if (r->flags & ~(DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_PAGE_FLIP_ASYNC))
		return -EINVAL;
	if (!c->active || !c->primary.fb)
		return -EINVAL;
	if (fb->width != c->primary.fb->width || fb->height != c->primary.fb->height ||
	    fb->format != c->primary.fb->format)
		return -EINVAL;
	if (state(c)->flip_pending)
		return -EBUSY;          /* (one at a time, as on Linux) */
	struct vwait w = { .kind = WAIT_FLIP, .file = io->file, .user_data = r->user_data,
			   .event = r->flags & DRM_MODE_PAGE_FLIP_EVENT };
	if (!(r->flags & DRM_MODE_PAGE_FLIP_ASYNC)) {
		/* (Room for the wait first: a flip done must be told.) */
		vblank_update(c);
		w.seq = state(c)->seq + 1;
	}
	struct vwait *later = malloc(sizeof(*later));
	if (!later)
		return -ENOMEM;
	int err = drv->page_flip(c, fb);
	if (err < 0) {
		free(later);
		return err;
	}
	c->primary.fb = fb;
	state(c)->flip_pending = true;
	if (err == DRM_FLIP_LATER) {
		/* (Its blank is counted once the driver shows it: drm_flip_shown.) */
		*later = w;
		state(c)->later = later;
		return 0;
	}
	free(later);
	/*
	 * Shown from the next blank (the device takes it then; a virtual
	 * one shows it now, which is as good), and done then; an async one
	 * is done now, its event with the last blank's time.
	 */
	if (vblank_wait(c, &w) < 0) {
		state(c)->flip_pending = false;
		if (w.event)
			vblank_event(io->file, DRM_EVENT_FLIP_COMPLETE, w.user_data, c);
	}
	return 0;
}

/* The CRTC of WAIT_VBLANK's type: its index in the type's bits, or the second. */
static struct drm_crtc *wait_crtc(uint32_t type)
{
	unsigned i = type & _DRM_VBLANK_SECONDARY ? 1 :
		     (type & _DRM_VBLANK_HIGH_CRTC_MASK) >> _DRM_VBLANK_HIGH_CRTC_SHIFT;
	return i < ncrtcs && crtcs[i]->active ? crtcs[i] : NULL;
}

/* A 32-bit sequence as the count's: the nearest (behind it by 2^31 at most). */
static uint64_t widen(uint32_t seq, uint64_t now)
{
	int64_t d = (int32_t)(seq - (uint32_t)now);
	return d < 0 && (uint64_t)-d > now ? 0 : now + d;     /* (0: before the first) */
}

/*
 * WAIT_VBLANK: the blank now (a sequence already come), an event at one
 * (_DRM_VBLANK_EVENT), or wait for it (put aside, answered then).
 */
static long wait_vblank(struct drm_req *io)
{
	union drm_wait_vblank *u = io->arg;
	uint32_t type = u->request.type;
	struct drm_crtc *c = wait_crtc(type);
	if (!c || (type & (_DRM_VBLANK_SIGNAL | _DRM_VBLANK_FLIP)))
		return -EINVAL;
	struct crtc_state *s = state(c);
	vblank_update(c);
	uint64_t seq = type & _DRM_VBLANK_RELATIVE ? s->seq + u->request.sequence :
			widen(u->request.sequence, s->seq);
	if ((type & _DRM_VBLANK_NEXTONMISS) && seq <= s->seq)
		seq = s->seq + 1;
	if (type & _DRM_VBLANK_EVENT) {
		struct vwait w = { .kind = WAIT_EVENT, .file = io->file, .seq = seq,
				   .user_data = u->request.signal };
		int err = vblank_wait(c, &w);
		if (err)
			return err;
		u->reply = (struct drm_wait_vblank_reply){ .type = type, .sequence = (uint32_t)seq };
		return 0;
	}
	if (seq > s->seq) {
		struct vwait w = { .kind = WAIT_BLOCK, .file = io->file, .seq = seq,
				   .token = io->token, .type = type };
		int err = vblank_wait(c, &w);
		return err ? err : SERVER_DEFER;
	}
	u->reply = (struct drm_wait_vblank_reply){
		.type = type, .sequence = (uint32_t)s->seq,
		.tval_sec = s->ns / 1000000000, .tval_usec = s->ns % 1000000000 / 1000,
	};
	return 0;
}

static long get_sequence(struct drm_req *io)
{
	struct drm_crtc_get_sequence *r = io->arg;
	struct drm_crtc *c = obj_find(r->crtc_id, DRM_MODE_OBJECT_CRTC);
	if (!c)
		return -ENOENT;
	vblank_update(c);
	r->active = c->active;
	r->sequence = state(c)->seq;
	r->sequence_ns = state(c)->ns;
	return 0;
}

static long queue_sequence(struct drm_req *io)
{
	struct drm_crtc_queue_sequence *r = io->arg;
	struct drm_crtc *c = obj_find(r->crtc_id, DRM_MODE_OBJECT_CRTC);
	if (!c)
		return -ENOENT;
	if (!c->active || (r->flags & ~(DRM_CRTC_SEQUENCE_RELATIVE | DRM_CRTC_SEQUENCE_NEXT_ON_MISS)))
		return -EINVAL;
	vblank_update(c);
	uint64_t now = state(c)->seq;
	uint64_t seq = r->flags & DRM_CRTC_SEQUENCE_RELATIVE ? now + r->sequence : r->sequence;
	if ((r->flags & DRM_CRTC_SEQUENCE_NEXT_ON_MISS) && seq <= now)
		seq = now + 1;
	struct vwait w = { .kind = WAIT_SEQUENCE, .file = io->file, .seq = seq,
			   .user_data = r->user_data };
	r->sequence = seq;
	return vblank_wait(c, &w);
}

/* CURSOR and CURSOR2 (with a hotspot): a buffer for the cursor, or none; where it is. */
static long set_cursor(struct drm_req *io, const struct drm_mode_cursor *r, int32_t hot_x,
		       int32_t hot_y)
{
	struct drm_crtc *c = obj_find(r->crtc_id, DRM_MODE_OBJECT_CRTC);
	if (!c)
		return -ENOENT;
	if (!drv->cursor_set)
		return -ENXIO;          /* (programs draw one themselves) */
	if (!r->flags || (r->flags & ~(DRM_MODE_CURSOR_BO | DRM_MODE_CURSOR_MOVE)))
		return -EINVAL;
	struct crtc_state *s = state(c);
	if (r->flags & DRM_MODE_CURSOR_MOVE) {
		/* (First: a buffer shown below is shown where it is to be.) */
		int err = drv->cursor_move(c, r->x, r->y);
		if (err)
			return err;
		s->cursor_x = r->x;
		s->cursor_y = r->y;
	}
	if (r->flags & DRM_MODE_CURSOR_BO) {
		struct drm_bo *bo = NULL;
		if (r->handle) {
			bo = drm_bo_lookup(io->file, r->handle);
			if (!bo)
				return -ENOENT;
			if (!r->width || !r->height || r->width > drv->cursor_width ||
			    r->height > drv->cursor_height || bo->bpp != 32 ||
			    r->width > bo->width || r->height > bo->height)
				return -EINVAL;
		}
		return cursor_show(c, bo, r->width, r->height, hot_x, hot_y);
	}
	return 0;
}

static long cursor(struct drm_req *io)
{
	return set_cursor(io, io->arg, 0, 0);
}

static long cursor2(struct drm_req *io)
{
	const struct drm_mode_cursor2 *r2 = io->arg;
	struct drm_mode_cursor r = { r2->flags, r2->crtc_id, r2->x, r2->y, r2->width,
				     r2->height, r2->handle };
	return set_cursor(io, &r, r2->hot_x, r2->hot_y);
}

static long no_gamma(struct drm_req *io)
{
	return -ENOSYS;                 /* (as Linux says it: no gamma ramp to set) */
}

typedef long ioctl_fn(struct drm_req *io);

static const struct {
	uint32_t request;
	ioctl_fn *fn;
	unsigned flags;                 /* DRM_REQ_* */
} ioctls[] = {
	{ DRM_IOCTL_VERSION, version, DRM_REQ_RENDER },
	{ DRM_IOCTL_GET_UNIQUE, get_unique, 0 },
	{ DRM_IOCTL_GET_MAGIC, get_magic, 0 },
	{ DRM_IOCTL_AUTH_MAGIC, auth_magic, DRM_REQ_MASTER },
	{ DRM_IOCTL_GET_CAP, get_cap, DRM_REQ_RENDER },
	{ DRM_IOCTL_SET_CLIENT_CAP, set_client_cap, 0 },
	{ DRM_IOCTL_SET_MASTER, set_master, 0 },
	{ DRM_IOCTL_DROP_MASTER, drop_master, 0 },
	{ DRM_IOCTL_GEM_CLOSE, gem_close, DRM_REQ_RENDER },
	{ DRM_IOCTL_PRIME_HANDLE_TO_FD, prime_handle_to_fd, DRM_REQ_RENDER },
	{ DRM_IOCTL_PRIME_FD_TO_HANDLE, prime_fd_to_handle, DRM_REQ_RENDER },
	{ DRM_IOCTL_MODE_GETRESOURCES, get_resources, 0 },
	{ DRM_IOCTL_MODE_GETCRTC, get_crtc, 0 },
	{ DRM_IOCTL_MODE_SETCRTC, set_crtc, DRM_REQ_MASTER },
	{ DRM_IOCTL_MODE_GETENCODER, get_encoder, 0 },
	{ DRM_IOCTL_MODE_GETCONNECTOR, get_connector, 0 },
	{ DRM_IOCTL_MODE_GETPROPERTY, get_property, 0 },
	{ DRM_IOCTL_MODE_GETPROPBLOB, get_blob, 0 },
	{ DRM_IOCTL_MODE_SETPROPERTY, set_property, DRM_REQ_MASTER },
	{ DRM_IOCTL_MODE_OBJ_GETPROPERTIES, obj_get_properties, 0 },
	{ DRM_IOCTL_MODE_OBJ_SETPROPERTY, obj_set_property, DRM_REQ_MASTER },
	{ DRM_IOCTL_MODE_GETPLANERESOURCES, get_plane_resources, 0 },
	{ DRM_IOCTL_MODE_GETPLANE, get_plane, 0 },
	{ DRM_IOCTL_MODE_CREATE_DUMB, create_dumb, 0 },
	{ DRM_IOCTL_MODE_MAP_DUMB, map_dumb, 0 },
	{ DRM_IOCTL_MODE_DESTROY_DUMB, destroy_dumb, 0 },
	{ DRM_IOCTL_MODE_ADDFB, add_fb, 0 },
	{ DRM_IOCTL_MODE_ADDFB2, add_fb2, 0 },
	{ DRM_IOCTL_MODE_RMFB, rm_fb, 0 },
	{ DRM_IOCTL_MODE_GETFB, get_fb, 0 },
	{ DRM_IOCTL_MODE_DIRTYFB, dirty_fb, 0 },
	{ DRM_IOCTL_MODE_PAGE_FLIP, page_flip, DRM_REQ_MASTER },
	{ DRM_IOCTL_MODE_CURSOR, cursor, DRM_REQ_MASTER },
	{ DRM_IOCTL_MODE_CURSOR2, cursor2, DRM_REQ_MASTER },
	{ DRM_IOCTL_WAIT_VBLANK, wait_vblank, 0 },
	{ DRM_IOCTL_CRTC_GET_SEQUENCE, get_sequence, 0 },
	{ DRM_IOCTL_CRTC_QUEUE_SEQUENCE, queue_sequence, 0 },
	{ DRM_IOCTL_MODE_GETGAMMA, no_gamma, 0 },
	{ DRM_IOCTL_MODE_SETGAMMA, no_gamma, DRM_REQ_MASTER },
	{ DRM_IOCTL_INIX_CONSOLE, inix_console, 0 },
	{ DRM_IOCTL_INIX_PCIINFO, inix_pciinfo, DRM_REQ_RENDER },
	{ DRM_IOCTL_INIX_BACKLIGHT, inix_backlight, 0 },
	{ DRM_IOCTL_INIX_USER_MODE, inix_user_mode, 0 },
};

/*
 * A request: find the struct and the arrays given in the request's
 * bulk data, and room for those going back; do it; pack the struct and
 * those arrays, each as long as it turned out (or as there was room
 * for), into the reply.
 */
static long do_ioctl(struct drm_file *f, struct ipc_msg *req, char *buf, struct ipc_msg *reply)
{
	static uint64_t arg[MAX_ARG / 8];
	static char out[IPC_MAX_BULK];
	uint32_t request = req->w[0];
	size_t size = _IOC_SIZE(request);
	size_t i;

	if (_IOC_TYPE(request) != DRM_IOCTL_BASE)
		return -ENOTTY;
	ioctl_fn *fn = NULL;
	unsigned flags = 0;
	for (i = 0; i < sizeof(ioctls) / sizeof(ioctls[0]) && !fn; i++)
		if (ioctls[i].request == request) {
			fn = ioctls[i].fn;
			flags = ioctls[i].flags;
		}
	for (i = 0; i < drv->nioctls && !fn; i++)
		if (drv->ioctls[i].request == request) {
			fn = drv->ioctls[i].fn;
			flags = drv->ioctls[i].flags;
		}
	if (!fn || size > sizeof(arg))
		return -EINVAL;
	if ((flags & DRM_REQ_MASTER) && f != master && !(f->console && !master))
		return -EACCES;
	if (f->render && !(flags & DRM_REQ_RENDER))
		return -EACCES;

	struct drm_req io = { .file = f, .token = req->token, .arg = arg,
			      .d = drm_ipc_find(request),
			      .handle = req->tag & IPC_TAG_HANDLE ? (int)req->w[3] : -1,
			      .reply_handle = -1 };
	size_t head = io.d ? DRM_IPC_ALIGN(size) : size, at = head, out_at = head;
	memset(arg, 0, sizeof(arg));
	if (_IOC_DIR(request) & _IOC_WRITE) {
		if (req->rlen < size)
			return -EINVAL;
		memcpy(arg, buf, size);
	}
	for (unsigned a = 0; io.d && a < io.d->narrays; a++) {
		long n = drm_ipc_count(io.d, a, arg, io.in);
		if (n < 0)
			return -E2BIG;
		size_t len = DRM_IPC_ALIGN(n * io.d->a[a].size);
		io.len[a] = n;
		if (io.d->a[a].flags & DRM_IPC_IN) {
			if (at + len > req->rlen)
				return -EINVAL;
			io.in[a] = buf + at;
			at += len;
		} else {
			if (out_at + len > sizeof(out))
				return -E2BIG;
			io.out[a] = out + out_at;
			out_at += len;
		}
	}
	long r = fn(&io);
	if (r == SERVER_DEFER)
		return r;               /* (answered later, by the request itself) */
	if (r >= 0 && io.reply_handle >= 0) {
		reply->tag = IPC_TAG_HANDLE;
		reply->w[3] = io.reply_handle;
	}
	if (r < 0 || !(_IOC_DIR(request) & _IOC_READ))
		return r;

	/* The struct, then each array back where the client will look for it. */
	memcpy(out, arg, size);
	memset(out + size, 0, head - size);
	out_at = head;
	for (unsigned a = 0; io.d && a < io.d->narrays; a++) {
		if (!(io.d->a[a].flags & DRM_IPC_OUT))
			continue;
		long now = drm_ipc_count(io.d, a, arg, io.in);
		size_t n = now < 0 || now > io.len[a] ? (size_t)io.len[a] : (size_t)now;
		size_t len = n * io.d->a[a].size;
		memmove(out + out_at, io.out[a], len);
		memset(out + out_at + len, 0, DRM_IPC_ALIGN(len) - len);
		out_at += DRM_IPC_ALIGN(len);
	}
	reply->sbuf = out;
	reply->slen = out_at;
	return r;
}

/* Events, as many whole ones as fit; with none, wait (unless IO_NOWAIT). */
static long do_read(struct drm_file *f, struct ipc_msg *req, struct ipc_msg *reply)
{
	size_t max = req->w[1] < IPC_MAX_BULK ? req->w[1] : IPC_MAX_BULK, n = 0;
	if (f->nevents == 0) {
		if (req->w[2] & IO_NOWAIT)
			return -EAGAIN;
		if (f->reader)
			return -EBUSY;          /* (one reader at a time) */
		f->reader = req->token;
		f->reader_max = max;
		return SERVER_DEFER;
	}
	while (n < f->nevents) {
		const struct drm_event *e = (const void *)(f->events + n);
		if (n + e->length > max)
			break;
		n += e->length;
	}
	if (n == 0)
		return -EINVAL;                 /* (no room for even one) */
	static char copy[EVENTS_MAX];
	memcpy(copy, f->events, n);
	memmove(f->events, f->events + n, f->nevents - n);
	f->nevents -= n;
	reply->sbuf = copy;
	reply->slen = n;
	return n;
}

/* mmap of a buffer: its memory object, by the offset MAP_DUMB gave. */
static long do_map(struct drm_file *f, struct ipc_msg *req, struct ipc_msg *reply)
{
	uint64_t off = req->w[0], len = req->w[1];
	for (uint32_t i = 0; i < f->nbos; i++) {
		struct drm_bo *bo = f->bos[i];
		if (!bo || off < bo->offset || off - bo->offset >= bo->size)
			continue;
		uint64_t in = off - bo->offset;
		if (len > bo->size - in)
			return -EINVAL;
		int h = sys_handle_dup(bo->memobj, req->w[2] & PROT_WRITE ? 0 : MEMOBJ_RDONLY);
		if (h < 0)
			return h;
		reply->tag = IPC_TAG_HANDLE;
		reply->w[1] = in;
		reply->w[3] = h;
		return 0;
	}
	return -EINVAL;
}

/* ------------------------------------------------------- the files */



static int d_lookup(const char *path, struct fs_node **node)
{
	if (!*path)
		*node = &root;
	else if (strcmp(path, card.name) == 0)
		*node = &card;
	else if (strcmp(path, render.name) == 0)
		*node = &render;
	else
		return -ENOENT;
	return 0;
}

static int d_stat(struct fs_node *n, struct stat *st)
{
	*st = (struct stat){
		.st_ino = n->ino,
		.st_mode = n->dir ? S_IFDIR | 0755 : S_IFCHR | 0666,
		.st_nlink = n->dir ? 2 : 1,
		.st_rdev = n->dir ? 0 : makedev(226, n->minor),
	};
	return 0;
}

static ssize_t d_read(struct fs_node *n, off_t off, void *buf, size_t len)
{
	return n->dir ? -EISDIR : -EINVAL;
}

static int d_readdir(struct fs_node *n, uint64_t *cookie, struct fs_dirbuf *b)
{
	static const struct fs_node dot = { ".", 1, 0, true, false },
				    dotdot = { "..", 1, 0, true, false };
	static const struct fs_node *const nodes[] = { &dot, &dotdot, &card, &render };
	for (; *cookie < sizeof(nodes) / sizeof(nodes[0]); ++*cookie) {
		const struct fs_node *e = nodes[*cookie];
		if (!fs_dirbuf_add(b, e->ino, e->dir ? DT_DIR : DT_CHR, e->name, strlen(e->name)))
			break;
	}
	return 0;
}

static int d_open(struct fs_node *n, int flags, const struct cred *cr, void **state)
{
	struct drm_file *f = calloc(1, sizeof(*f));
	if (!f)
		return -ENOMEM;
	f->kind = FILE_CARD;
	f->root = cred_is_root(cr);
	f->render = n->render;
	int err = drv->open ? drv->open(f) : 0;
	if (err) {
		free(f);
		return err;
	}
	f->next = files;
	files = f;
	/* (The first to open, as on Linux; for reading only, it only looks: display(8).) */
	if (!master && !f->render && (flags & O_ACCMODE) != O_RDONLY)
		master_is(f);
	*state = f;
	return 0;
}

static long d_request(void *state, struct ipc_msg *req, void *buf, struct ipc_msg *reply)
{
	struct drm_file *f = state;
	if (f->kind == FILE_DMABUF)
		return dmabuf_request(state, req, reply);
	switch (IPC_LABEL(req->tag)) {
	case FILE_IOCTL:
		return do_ioctl(f, req, buf, reply);
	case FILE_READ:
		return do_read(f, req, reply);
	case FILE_WRITE:
		return -EINVAL;
	case FILE_MAP:
		return do_map(f, req, reply);
	case FILE_POLL:
		return server_poll(&f->watchers, req, f->nevents ? EPOLLIN | EPOLLOUT : EPOLLOUT);
	default:
		return FS_UNHANDLED;
	}
}

static void d_release(void *state)
{
	struct drm_file *f = state;
	if (f->kind == FILE_DMABUF) {
		drm_bo_put(((struct dmabuf *)state)->bo);
		free(state);
		return;
	}
	vblank_forget(f);               /* (first: a CRTC turned off below would tell it) */
	for (uint32_t i = 0; i < nobjs; i++) {
		struct drm_fb *fb = objs[i].p;
		if (objs[i].type == DRM_MODE_OBJECT_FB && fb->owner == f)
			fb_remove(fb);
	}
	for (uint32_t i = 0; i < f->nbos; i++)
		if (f->bos[i])
			handle_drop(f, i + 1);
	if (drv->close)
		drv->close(f);
	for (struct drm_file **p = &files; *p; p = &(*p)->next)
		if (*p == f) {
			*p = f->next;
			break;
		}
	if (master == f)
		master_is(NULL);        /* (after its framebuffers went: the console draws again) */
	server_unwatch(&f->watchers);
	free(f->bos);
	free(f);
}

static void d_notify(void)
{
	if (!drv->vblank_irq)
		vblank_run_all();       /* (the clock's thread, perhaps) */
	if (drv->notify)
		drv->notify();
}

void drm_notify(void)
{
	fs_notify();
}

static const struct fs_ops ops = {
	.lookup = d_lookup,
	.stat = d_stat,
	.read = d_read,
	.readdir = d_readdir,
	.open = d_open,
	.request = d_request,
	.release = d_release,
	.notify = d_notify,
};

void drm_serve(const struct drm_driver *d)
{
	drv = d;
	for (unsigned i = 0; i < ncrtcs && drv->cursor_set; i++) {
		struct drm_plane *p = &crtcs[i]->cursor;
		p->id = obj_add(DRM_MODE_OBJECT_PLANE, p);
		p->type = DRM_PLANE_TYPE_CURSOR;
		p->home = crtcs[i];
	}
	prop_type.id = obj_add(DRM_MODE_OBJECT_PROPERTY, &prop_type);
	prop_dpms.id = obj_add(DRM_MODE_OBJECT_PROPERTY, &prop_dpms);
	prop_edid.id = obj_add(DRM_MODE_OBJECT_PROPERTY, &prop_edid);
	fs_serve(&ops);
}
