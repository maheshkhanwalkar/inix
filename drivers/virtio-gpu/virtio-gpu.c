/*
 * virtio-gpu: the graphics driver for virtual machines' virtio GPU
 * (QEMU's virtio-gpu-pci and virtio-vga; the virtio specification's
 * section 5.7), its 2D part: framebuffers shown on its scanouts.
 *
 * Each scanout is a CRTC with a virtual encoder and connector
 * (libdrmsrv), whose modes are the size the host's window has, and the
 * usual smaller ones.  A buffer is a host resource of the same size,
 * whose memory ("backing") is ours: a DMA memory object, which clients
 * map and draw in.  Showing it is three commands: copy what changed
 * into the host's copy (TRANSFER_TO_HOST_2D), show the resource on the
 * scanout (SET_SCANOUT) and have the host draw it (RESOURCE_FLUSH).  So
 * programs say what they changed (DIRTYFB), or flip to another buffer;
 * drawing alone shows nothing.
 *
 * With the host's 3D (virgl, VIRTIO_GPU_F_VIRGL), it serves Linux's
 * virtio-gpu requests too (<drm/virtgpu_drm.h>), Mesa's virgl driver's:
 * each client a context of its own on the host (made when it first
 * needs one), buffers that are the host's 3D resources (with our memory
 * as their backing, which they are copied to and from: transfers), and
 * the contexts' command streams, which the host runs.  Nothing is in
 * the guest's hands but the copies: a command's response comes when
 * the host has done it, transfers included, so that waiting for a
 * buffer (VIRTGPU_WAIT) is done by then, and no fences are needed.
 *
 * Commands go on the control queue one at a time, each waited for:
 * requests are served one at a time anyway (libdrmsrv).  A thread takes
 * the device's interrupt (one for everything): it wakes the command
 * waiting, and when the host's displays changed (its window was
 * resized, say), has notify look at them again, with the requests, and
 * tell the console (drm_hotplug).
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <drm/drm_fourcc.h>
#include <drm/virtgpu_drm.h>
#include <inix/drmsrv.h>
#include <inix/ipc.h>
#include <inix/sys.h>
#include <inix/thread.h>
#include <inix/virtio.h>
#include "virtio-gpu.h"

#define TIMEOUT_NS      5000000000ull   /* for any command */
#define MAX_ENTRIES     16384           /* backing pages of a buffer (64 MiB, scattered) */
#define CMD_SIZE        (sizeof(struct gpu_attach_backing) + MAX_ENTRIES * \
			 sizeof(struct gpu_mem_entry))
#define RESP_SIZE       16384           /* (a capset, the largest) */
#define MAX_CAPSETS     8

static struct virtio_dev dev;
static struct virtq ctrlq;
static uint8_t *cmd_buf, *resp_buf;     /* DMA memory, for commands and responses */
static uint64_t cmd_pa, resp_pa;
static int dma_res;                     /* our PCI function's device resource */
static uint32_t next_resource = 1;
static int done = -1;                   /* the interrupt thread says on it: a command may be */

static bool virgl;                      /* the host does 3D */
static uint32_t next_ctx = 1;

/* The host's capability sets (what its 3D does), and the last of each asked for. */
static struct capset {
	uint32_t id, max_version, max_size;
	uint32_t version;               /* of data */
	void *data;
} capsets[MAX_CAPSETS];
static unsigned ncapsets;

static unsigned nscanouts;
static struct drm_crtc *crtcs[GPU_MAX_SCANOUTS];
static struct drm_connector *conns[GPU_MAX_SCANOUTS];

/* A buffer's host resource. */
struct resource {
	uint32_t id;
	bool is3d;              /* a 3D one: its contents are the host's (no 2D transfers) */
};

/* A client's: its host context (0: none yet). */
struct client {
	uint32_t ctx;
};

/*
 * Send the command in cmd_buf (len bytes, its header first) and wait
 * for the response, resp_len bytes in resp_buf: 0 if it is one of the
 * OK ones, -EIO if not, -ETIMEDOUT if it never comes.
 */
static int command(size_t len, size_t resp_len)
{
	struct virtq_buf bufs[2] = { { cmd_pa, len }, { resp_pa, resp_len } };
	uint64_t deadline = sys_clock() + TIMEOUT_NS;

	memset(resp_buf, 0, resp_len);
	if (virtq_add(&ctrlq, bufs, 1, 1, cmd_buf) < 0)
		return -EIO;
	virtq_kick(&ctrlq);
	while (!virtq_used(&ctrlq, NULL)) {
		struct ipc_msg m = { 0 };
		long r = done >= 0 ? ipc_recv_until(done, deadline, &m) : virtio_wait(&dev, deadline);
		if (r == -ETIMEDOUT) {
			syslog(LOG_ERR, "card0: the device does not answer");
			return -ETIMEDOUT;
		}
	}
	uint32_t type = ((struct gpu_hdr *)resp_buf)->type;
	if (type < GPU_RESP_OK_NODATA || type >= GPU_RESP_ERR_UNSPEC) {
		syslog(LOG_WARNING, "card0: command %#x failed: %#x",
		       ((struct gpu_hdr *)cmd_buf)->type, type);
		return -EIO;
	}
	return 0;
}

/* A command with no more to its response than the header. */
#define SIMPLE(type, ...) ({ \
	*(type *)cmd_buf = (type){ __VA_ARGS__ }; \
	command(sizeof(type), sizeof(struct gpu_hdr)); \
})

static int transfer(uint32_t res, struct gpu_rect r, uint32_t pitch)
{
	return SIMPLE(struct gpu_transfer_to_host_2d, .hdr.type = GPU_CMD_TRANSFER_TO_HOST_2D,
		      .r = r, .offset = (uint64_t)r.y * pitch + r.x * 4, .resource_id = res);
}

static int flush(uint32_t res, struct gpu_rect r)
{
	return SIMPLE(struct gpu_resource_flush, .hdr.type = GPU_CMD_RESOURCE_FLUSH, .r = r,
		      .resource_id = res);
}

static int set_scanout(unsigned scanout, uint32_t res, struct gpu_rect r)
{
	return SIMPLE(struct gpu_set_scanout, .hdr.type = GPU_CMD_SET_SCANOUT, .r = r,
		      .scanout_id = scanout, .resource_id = res);
}

/* ----------------------------------------------------------- displays */

/*
 * The scanout's EDID, which the host makes (GPU_F_EDID): its size, and
 * its "EDID" property.  Its modes stay ours (drm_connector_modes, after):
 * the host's display takes any size.
 */
static void edid(unsigned scanout)
{
	if (!(dev.features & GPU_F_EDID))
		return;
	*(struct gpu_get_edid *)cmd_buf = (struct gpu_get_edid){
		.hdr.type = GPU_CMD_GET_EDID, .scanout = scanout };
	if (command(sizeof(struct gpu_get_edid), sizeof(struct gpu_resp_edid)) < 0)
		return;
	const struct gpu_resp_edid *r = (const void *)resp_buf;
	if (r->hdr.type == GPU_RESP_OK_EDID && r->size <= sizeof(r->edid))
		drm_connector_edid(conns[scanout], r->edid, r->size);
}

/* What the host shows: which scanouts are enabled, and how big. */
static void detect(void)
{
	*(struct gpu_hdr *)cmd_buf = (struct gpu_hdr){ .type = GPU_CMD_GET_DISPLAY_INFO };
	if (command(sizeof(struct gpu_hdr), sizeof(struct gpu_resp_display_info)) < 0)
		return;
	const struct gpu_resp_display_info *info = (const void *)resp_buf;
	for (unsigned i = 0; i < nscanouts; i++) {
		const struct gpu_display_one *d = &info->pmodes[i];
		uint32_t w = d->r.width ? d->r.width : 1024, h = d->r.height ? d->r.height : 768;
		conns[i]->connected = d->enabled;
		edid(i);
		drm_connector_modes(conns[i], w, h);
	}
}

/* The host's displays changed: look again, and say so. */
static void notify(void)
{
	uint32_t events = virtio_config32(&dev, GPU_CONFIG_EVENTS_READ);
	if (!(events & GPU_EVENT_DISPLAY))
		return;
	virtio_set_config32(&dev, GPU_CONFIG_EVENTS_CLEAR, events);
	detect();
	drm_hotplug();
}

/* The device's interrupts: for the command waiting, and display changes. */
static void interrupts(void *arg)
{
	(void)arg;
	for (;;) {
		struct ipc_msg m = { 0 };
		if (ipc_recv(dev.irq, &m) < 0)
			continue;
		ipc_notify(done, 1);
		if (virtio_config32(&dev, GPU_CONFIG_EVENTS_READ) & GPU_EVENT_DISPLAY)
			drm_notify();   /* (until notify clears it: more are harmless) */
	}
}

/* ------------------------------------------------------------ buffers */

/*
 * Memory for bo, bo->size bytes, as res's backing (its resource made):
 * a DMA memory object, whose pages the host is given, as runs of
 * contiguous ones.  On failure the resource is unreferenced.
 */
static int attach_backing(struct drm_bo *bo, struct resource *res)
{
	size_t npages = bo->size / 4096;
	uint64_t *pages = npages <= MAX_ENTRIES ? malloc(npages * sizeof(*pages)) : NULL;
	long h = pages ? sys_memobj_create_dma(bo->size, dma_res) : -ENOMEM;
	int err = -ENOMEM;
	if (h >= 0 && sys_memobj_pages(h, 0, pages, npages, dma_res) == (long)npages) {
		struct gpu_attach_backing *a = (void *)cmd_buf;
		struct gpu_mem_entry *e = (void *)(a + 1);
		uint32_t n = 0;
		for (size_t i = 0; i < npages; i++) {
			if (n > 0 && e[n - 1].addr + e[n - 1].length == pages[i])
				e[n - 1].length += 4096;
			else
				e[n++] = (struct gpu_mem_entry){ .addr = pages[i], .length = 4096 };
		}
		*a = (struct gpu_attach_backing){ .hdr.type = GPU_CMD_RESOURCE_ATTACH_BACKING,
						  .resource_id = res->id, .nr_entries = n };
		err = command(sizeof(*a) + n * sizeof(*e), sizeof(struct gpu_hdr));
	}
	free(pages);
	if (err) {
		if (h >= 0)
			sys_handle_close(h);
		SIMPLE(struct gpu_resource_unref, .hdr.type = GPU_CMD_RESOURCE_UNREF,
		       .resource_id = res->id);
		return err;
	}
	bo->memobj = h;
	bo->priv = res;
	return 0;
}

/* The host's format for a buffer of ours (XRGB8888, little endian: B, G, R, X). */
static int dumb_create(struct drm_bo *bo)
{
	bo->pitch = bo->width * 4;      /* (the host takes rows as long as the resource is wide) */
	bo->size = ((uint64_t)bo->pitch * bo->height + 4095) & ~4095ull;
	if (bo->size / 4096 > MAX_ENTRIES)
		return -ENOMEM;
	struct resource *res = calloc(1, sizeof(*res));
	if (!res)
		return -ENOMEM;
	res->id = next_resource++;
	int err = SIMPLE(struct gpu_resource_create_2d, .hdr.type = GPU_CMD_RESOURCE_CREATE_2D,
			 .resource_id = res->id, .format = GPU_FORMAT_B8G8R8X8_UNORM,
			 .width = bo->width, .height = bo->height);
	if (!err)
		err = attach_backing(bo, res);
	if (err)
		free(res);
	return err;
}

static void bo_free(struct drm_bo *bo)
{
	struct resource *res = bo->priv;
	/* (Unreferencing it takes its backing away too.) */
	SIMPLE(struct gpu_resource_unref, .hdr.type = GPU_CMD_RESOURCE_UNREF,
	       .resource_id = res->id);
	sys_handle_close(bo->memobj);
	free(res);
}

/* A framebuffer is shown as its buffer's resource: so it must be all of it. */
static int fb_create(struct drm_fb *fb)
{
	if (fb->offset || fb->pitch != fb->bo->pitch || fb->width != fb->bo->width ||
	    fb->height != fb->bo->height)
		return -EINVAL;
	return 0;
}

static uint32_t res_of(const struct drm_fb *fb)
{
	return ((struct resource *)fb->bo->priv)->id;
}

/* A 3D resource is drawn by the host: nothing of ours to copy. */
static int transfer_fb(const struct drm_fb *fb, struct gpu_rect r)
{
	if (((struct resource *)fb->bo->priv)->is3d)
		return 0;
	return transfer(res_of(fb), r, fb->pitch);
}

/* --------------------------------------------------------- scanouts */

static int show(struct drm_crtc *c, struct drm_fb *fb, uint32_t x, uint32_t y, uint32_t w,
		uint32_t h)
{
	struct gpu_rect r = { x, y, w, h };
	int err = transfer_fb(fb, r);
	if (!err)
		err = set_scanout(c->index, res_of(fb), r);
	if (!err)
		err = flush(res_of(fb), r);
	return err;
}

static int set_crtc(struct drm_crtc *c, struct drm_fb *fb, uint32_t x, uint32_t y,
		    const struct drm_mode_modeinfo *mode, struct drm_connector *conn)
{
	if (!fb)
		return set_scanout(c->index, 0, (struct gpu_rect){ 0 });
	return show(c, fb, x, y, mode->hdisplay, mode->vdisplay);
}

static int page_flip(struct drm_crtc *c, struct drm_fb *fb)
{
	return show(c, fb, c->x, c->y, c->mode.hdisplay, c->mode.vdisplay);
}

/* Copy what changed to the host and draw it, if the framebuffer is shown anywhere. */
static int dirty(struct drm_fb *fb, const struct drm_clip_rect *clips, unsigned n)
{
	struct drm_clip_rect all = { 0, 0, fb->width, fb->height };
	bool shown = false;
	for (unsigned i = 0; i < nscanouts; i++)
		shown |= crtcs[i]->primary.fb == fb;
	if (!shown)
		return 0;
	if (n == 0) {
		clips = &all;
		n = 1;
	}
	for (unsigned i = 0; i < n; i++) {
		uint32_t x1 = clips[i].x1, y1 = clips[i].y1;
		uint32_t x2 = clips[i].x2 < fb->width ? clips[i].x2 : fb->width;
		uint32_t y2 = clips[i].y2 < fb->height ? clips[i].y2 : fb->height;
		if (x1 >= x2 || y1 >= y2)
			continue;
		struct gpu_rect r = { x1, y1, x2 - x1, y2 - y1 };
		int err = transfer_fb(fb, r);
		if (!err)
			err = flush(res_of(fb), r);
		if (err)
			return err;
	}
	return 0;
}

/* ------------------------------------------------------------ cursors */

/*
 * The host draws the cursor, where its pointer is, from a 64 by 64 ARGB
 * resource of each scanout's, which the client's buffer is copied into
 * (so that its format and size need not be the host's).  Its commands
 * go on the cursor queue: a new image or none (UPDATE_CURSOR), or only
 * where it is (MOVE_CURSOR).  The host is told where the hotspot is.
 */
struct cursor {
	struct drm_bo bo;               /* the resource's backing (no client's) */
	struct resource res;
	uint32_t pixels[GPU_CURSOR_SIZE * GPU_CURSOR_SIZE];     /* what is copied to it */
	uint32_t hot_x, hot_y;
	int32_t x, y;                   /* its top left, on the scanout */
	bool made, shown;
};

static struct cursor cursors[GPU_MAX_SCANOUTS];
static struct virtq cursorq;
static uint8_t *cursor_buf;             /* DMA memory, for its commands */
static uint64_t cursor_pa;

/* Send the command in cursor_buf on the cursor queue, and wait until it is taken. */
static int cursor_command(void)
{
	struct virtq_buf buf = { cursor_pa, sizeof(struct gpu_update_cursor) };
	uint64_t deadline = sys_clock() + TIMEOUT_NS;

	if (virtq_add(&cursorq, &buf, 1, 0, cursor_buf) < 0)
		return -EIO;
	virtq_kick(&cursorq);
	while (!virtq_used(&cursorq, NULL)) {
		struct ipc_msg m = { 0 };
		long r = done >= 0 ? ipc_recv_until(done, deadline, &m) : virtio_wait(&dev, deadline);
		if (r == -ETIMEDOUT) {
			syslog(LOG_ERR, "card0: the device does not take the cursor");
			return -ETIMEDOUT;
		}
	}
	return 0;
}

/* Show scanout i's cursor resource (res 0: none) where it is, or move it there. */
static int cursor_send(unsigned i, uint32_t type, uint32_t res)
{
	struct cursor *cur = &cursors[i];
	int32_t x = cur->x + (int32_t)cur->hot_x, y = cur->y + (int32_t)cur->hot_y;
	*(struct gpu_update_cursor *)cursor_buf = (struct gpu_update_cursor){
		.hdr.type = type,
		.pos = { .scanout_id = i, .x = x > 0 ? x : 0, .y = y > 0 ? y : 0 },
		.resource_id = res, .hot_x = cur->hot_x, .hot_y = cur->hot_y,
	};
	return cursor_command();
}

/* The scanout's cursor resource, made the first time. */
static int cursor_make(struct cursor *cur)
{
	cur->res.id = next_resource++;
	cur->bo.size = sizeof(cur->pixels);
	int err = SIMPLE(struct gpu_resource_create_2d, .hdr.type = GPU_CMD_RESOURCE_CREATE_2D,
			 .resource_id = cur->res.id, .format = GPU_FORMAT_B8G8R8A8_UNORM,
			 .width = GPU_CURSOR_SIZE, .height = GPU_CURSOR_SIZE);
	if (!err)
		err = attach_backing(&cur->bo, &cur->res);
	cur->made = !err;
	return err;
}

static int cursor_set(struct drm_crtc *c, struct drm_bo *bo, uint32_t w, uint32_t h,
		      int32_t hot_x, int32_t hot_y)
{
	struct cursor *cur = &cursors[c->index];
	int err;

	if (!bo) {
		cur->shown = false;
		return cursor_send(c->index, GPU_CMD_UPDATE_CURSOR, 0);
	}
	if (((struct resource *)bo->priv)->is3d || hot_x < 0 || hot_y < 0 ||
	    (uint32_t)hot_x >= w || (uint32_t)hot_y >= h)
		return -EINVAL;         /* (a 3D buffer's contents are the host's) */
	if (!cur->made && (err = cursor_make(cur)) < 0)
		return err;
	/* The buffer's top left w by h, clear around it. */
	memset(cur->pixels, 0, sizeof(cur->pixels));
	for (uint32_t y = 0; y < h; y++)
		if ((err = sys_memobj_read(bo->memobj, (uint64_t)y * bo->pitch,
					   cur->pixels + y * GPU_CURSOR_SIZE, w * 4)) < 0)
			return err;
	if ((err = sys_memobj_write(cur->bo.memobj, 0, cur->pixels, sizeof(cur->pixels), 0)) < 0 ||
	    (err = transfer(cur->res.id, (struct gpu_rect){ 0, 0, GPU_CURSOR_SIZE, GPU_CURSOR_SIZE },
			    GPU_CURSOR_SIZE * 4)) < 0)
		return err;
	cur->hot_x = hot_x;
	cur->hot_y = hot_y;
	cur->shown = true;
	return cursor_send(c->index, GPU_CMD_UPDATE_CURSOR, cur->res.id);
}

static int cursor_move(struct drm_crtc *c, int32_t x, int32_t y)
{
	struct cursor *cur = &cursors[c->index];
	cur->x = x;
	cur->y = y;
	return cur->shown ? cursor_send(c->index, GPU_CMD_MOVE_CURSOR, cur->res.id) : 0;
}

/* ---------------------------------------------------------------- 3D */

/* What the host's 3D does: its capability sets' ids and sizes. */
static void capsets_init(void)
{
	unsigned n = virtio_config32(&dev, GPU_CONFIG_NUM_CAPSETS);
	for (unsigned i = 0; i < n && ncapsets < MAX_CAPSETS; i++) {
		*(struct gpu_get_capset_info *)cmd_buf = (struct gpu_get_capset_info){
			.hdr.type = GPU_CMD_GET_CAPSET_INFO, .capset_index = i };
		if (command(sizeof(struct gpu_get_capset_info),
			    sizeof(struct gpu_resp_capset_info)) < 0)
			continue;
		const struct gpu_resp_capset_info *info = (const void *)resp_buf;
		if (info->capset_max_size > RESP_SIZE - sizeof(struct gpu_hdr))
			continue;
		capsets[ncapsets++] = (struct capset){ .id = info->capset_id,
						       .max_version = info->capset_max_version,
						       .max_size = info->capset_max_size };
	}
}

static int client_open(struct drm_file *f)
{
	struct client *c = calloc(1, sizeof(*c));
	if (!c)
		return -ENOMEM;
	drm_file_set_priv(f, c);
	return 0;
}

/* (Its buffers are gone, detached from its context.) */
static void client_close(struct drm_file *f)
{
	struct client *c = drm_file_priv(f);
	if (c->ctx)
		SIMPLE(struct gpu_hdr, .type = GPU_CMD_CTX_DESTROY, .ctx_id = c->ctx);
	free(c);
}

/* f's host context, made the first time it needs one. */
static int ctx_of(struct drm_file *f, uint32_t *ctx)
{
	struct client *c = drm_file_priv(f);
	if (!virgl)
		return -ENODEV;
	if (!c->ctx) {
		struct gpu_ctx_create *cc = (void *)cmd_buf;
		*cc = (struct gpu_ctx_create){ .hdr.type = GPU_CMD_CTX_CREATE,
					       .hdr.ctx_id = next_ctx };
		cc->nlen = snprintf(cc->debug_name, sizeof(cc->debug_name), "inix-%u", next_ctx);
		int err = command(sizeof(*cc), sizeof(struct gpu_hdr));
		if (err)
			return err;
		c->ctx = next_ctx++;
	}
	*ctx = c->ctx;
	return 0;
}

/* f's buffer of handle, a 3D one. */
static struct resource *res_3d(struct drm_file *f, uint32_t handle)
{
	struct drm_bo *bo = drm_bo_lookup(f, handle);
	struct resource *res = bo ? bo->priv : NULL;
	return res && res->is3d ? res : NULL;
}

static long getparam(struct drm_req *r)
{
	struct drm_virtgpu_getparam *p = r->arg;
	int value = 0;
	switch (p->param) {
	case VIRTGPU_PARAM_3D_FEATURES:
		value = virgl;
		break;
	case VIRTGPU_PARAM_CAPSET_QUERY_FIX:
		value = 1;
		break;
	case VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs:
		for (unsigned i = 0; i < ncapsets; i++)
			if (capsets[i].id < 32)
				value |= 1 << capsets[i].id;
		break;
	case VIRTGPU_PARAM_RESOURCE_BLOB:       /* (none of these yet) */
	case VIRTGPU_PARAM_HOST_VISIBLE:
	case VIRTGPU_PARAM_CROSS_DEVICE:
	case VIRTGPU_PARAM_CONTEXT_INIT:
	case VIRTGPU_PARAM_EXPLICIT_DEBUG_NAME:
		break;
	default:
		return -EINVAL;
	}
	drm_req_put(r, 0, &value, 1);
	return 0;
}

/* A capability set, as the host has it in that version (kept: asked for again and again). */
static long get_caps(struct drm_req *r)
{
	struct drm_virtgpu_get_caps *g = r->arg;
	struct capset *c = NULL;
	for (unsigned i = 0; i < ncapsets && !c; i++)
		if (capsets[i].id == g->cap_set_id)
			c = &capsets[i];
	if (!c || g->cap_set_ver > c->max_version)
		return -EINVAL;
	if (!c->data || c->version != g->cap_set_ver) {
		void *data = malloc(c->max_size);
		if (!data)
			return -ENOMEM;
		*(struct gpu_get_capset *)cmd_buf = (struct gpu_get_capset){
			.hdr.type = GPU_CMD_GET_CAPSET, .capset_id = c->id,
			.capset_version = g->cap_set_ver };
		int err = command(sizeof(struct gpu_get_capset),
				  sizeof(struct gpu_hdr) + c->max_size);
		if (err) {
			free(data);
			return err;
		}
		memcpy(data, resp_buf + sizeof(struct gpu_hdr), c->max_size);
		free(c->data);
		c->data = data;
		c->version = g->cap_set_ver;
	}
	drm_req_put(r, 0, c->data, g->size < c->max_size ? g->size : c->max_size);
	return 0;
}

/* A 3D resource, with size bytes of our memory as its backing, attached to f's context. */
static long resource_create(struct drm_req *r)
{
	struct drm_virtgpu_resource_create *rc = r->arg;
	uint32_t ctx;
	int err = ctx_of(r->file, &ctx);
	if (err)
		return err;
	uint64_t size = ((uint64_t)(rc->size ? rc->size : 1) + 4095) & ~4095ull;
	if (size / 4096 > MAX_ENTRIES)
		return -ENOMEM;
	struct drm_bo *bo = drm_bo_new();
	struct resource *res = calloc(1, sizeof(*res));
	if (!bo || !res) {
		free(bo);
		free(res);
		return -ENOMEM;
	}
	res->id = next_resource++;
	res->is3d = true;
	bo->size = size;
	bo->width = rc->width;
	bo->height = rc->height;
	bo->pitch = rc->stride;
	bo->bpp = 32;
	err = SIMPLE(struct gpu_resource_create_3d, .hdr.type = GPU_CMD_RESOURCE_CREATE_3D,
		     .resource_id = res->id, .target = rc->target, .format = rc->format,
		     .bind = rc->bind, .width = rc->width, .height = rc->height,
		     .depth = rc->depth, .array_size = rc->array_size,
		     .last_level = rc->last_level, .nr_samples = rc->nr_samples,
		     .flags = rc->flags);
	if (!err)
		err = attach_backing(bo, res);  /* (unreferencing the resource if not) */
	if (err) {
		free(res);
		free(bo);
		return err;
	}
	/* bo is whole now: drm_bo_put frees all of it.  (Attached to the context: bo_open.) */
	if (!(rc->bo_handle = drm_bo_handle(r->file, bo))) {
		drm_bo_put(bo);
		return -ENOMEM;
	}
	rc->res_handle = res->id;
	return 0;
}

/*
 * A client has a handle for a buffer: a 3D one is attached to its
 * context (made now if need be), so its commands may use it, whoever
 * made it (PRIME); and detached when the handle goes.
 */
static int bo_open(struct drm_file *f, struct drm_bo *bo)
{
	struct resource *res = bo->priv;
	uint32_t ctx;
	if (!res->is3d)
		return 0;
	int err = ctx_of(f, &ctx);
	if (!err)
		err = SIMPLE(struct gpu_ctx_resource, .hdr.type = GPU_CMD_CTX_ATTACH_RESOURCE,
			     .hdr.ctx_id = ctx, .resource_id = res->id);
	return err;
}

static void bo_close(struct drm_file *f, struct drm_bo *bo)
{
	struct resource *res = bo->priv;
	struct client *c = drm_file_priv(f);
	if (res->is3d && c->ctx)
		SIMPLE(struct gpu_ctx_resource, .hdr.type = GPU_CMD_CTX_DETACH_RESOURCE,
		       .hdr.ctx_id = c->ctx, .resource_id = res->id);
}

static long resource_info(struct drm_req *r)
{
	struct drm_virtgpu_resource_info *ri = r->arg;
	struct drm_bo *bo = drm_bo_lookup(r->file, ri->bo_handle);
	if (!bo)
		return -ENOENT;
	ri->res_handle = ((struct resource *)bo->priv)->id;
	ri->size = bo->size;
	ri->blob_mem = 0;
	return 0;
}

static long map(struct drm_req *r)
{
	struct drm_virtgpu_map *m = r->arg;
	struct drm_bo *bo = drm_bo_lookup(r->file, m->handle);
	if (!bo)
		return -ENOENT;
	m->offset = bo->offset;
	return 0;
}

/* The context's commands, for the host to run (fences and syncobjs: not yet). */
static long execbuffer(struct drm_req *r)
{
	struct drm_virtgpu_execbuffer *e = r->arg;
	uint32_t ctx;
	if (e->flags || e->num_in_syncobjs || e->num_out_syncobjs)
		return -EINVAL;
	const uint32_t *handles = r->in[1];
	for (uint32_t i = 0; i < e->num_bo_handles; i++)
		if (!drm_bo_lookup(r->file, handles[i]))
			return -ENOENT;
	if (sizeof(struct gpu_cmd_submit) + e->size > CMD_SIZE)
		return -E2BIG;
	int err = ctx_of(r->file, &ctx);
	if (err)
		return err;
	struct gpu_cmd_submit *c = (void *)cmd_buf;
	*c = (struct gpu_cmd_submit){ .hdr.type = GPU_CMD_SUBMIT_3D, .hdr.ctx_id = ctx,
				      .size = e->size };
	memcpy(c + 1, r->in[0], e->size);
	return command(sizeof(*c) + e->size, sizeof(struct gpu_hdr));
}

/* A copy between a buffer's memory and the host's resource (the two have one layout). */
static long transfer_3d(struct drm_req *r, uint32_t type)
{
	const struct drm_virtgpu_3d_transfer_to_host *t = r->arg;
	struct resource *res = res_3d(r->file, t->bo_handle);
	uint32_t ctx;
	if (!res)
		return -ENOENT;
	int err = ctx_of(r->file, &ctx);
	if (err)
		return err;
	return SIMPLE(struct gpu_transfer_host_3d, .hdr.type = type, .hdr.ctx_id = ctx,
		      .box = { t->box.x, t->box.y, t->box.z, t->box.w, t->box.h, t->box.d },
		      .offset = t->offset, .resource_id = res->id, .level = t->level,
		      .stride = t->stride, .layer_stride = t->layer_stride);
}

static long transfer_to_host(struct drm_req *r)
{
	return transfer_3d(r, GPU_CMD_TRANSFER_TO_HOST_3D);
}

static long transfer_from_host(struct drm_req *r)
{
	return transfer_3d(r, GPU_CMD_TRANSFER_FROM_HOST_3D);
}

/* Done with already: every command was waited for. */
static long wait_bo(struct drm_req *r)
{
	const struct drm_virtgpu_3d_wait *w = r->arg;
	return drm_bo_lookup(r->file, w->handle) ? 0 : -ENOENT;
}

static const struct drm_driver_ioctl ioctls[] = {
	{ DRM_IOCTL_VIRTGPU_GETPARAM, getparam, DRM_REQ_RENDER },
	{ DRM_IOCTL_VIRTGPU_GET_CAPS, get_caps, DRM_REQ_RENDER },
	{ DRM_IOCTL_VIRTGPU_RESOURCE_CREATE, resource_create, DRM_REQ_RENDER },
	{ DRM_IOCTL_VIRTGPU_RESOURCE_INFO, resource_info, DRM_REQ_RENDER },
	{ DRM_IOCTL_VIRTGPU_MAP, map, DRM_REQ_RENDER },
	{ DRM_IOCTL_VIRTGPU_EXECBUFFER, execbuffer, DRM_REQ_RENDER },
	{ DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST, transfer_to_host, DRM_REQ_RENDER },
	{ DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST, transfer_from_host, DRM_REQ_RENDER },
	{ DRM_IOCTL_VIRTGPU_WAIT, wait_bo, DRM_REQ_RENDER },
};

static struct drm_inix_pciinfo pciinfo;     /* (main) */

static const struct drm_driver driver = {
	.name = "virtio_gpu", .desc = "virtio GPU", .date = "0",
	/* (0.0: no fences, which Mesa's virgl driver asks for from 0.1) */
	.major = 0, .minor = 0, .patchlevel = 0,
	.pci = &pciinfo,
	.max_width = 8192, .max_height = 8192,
	.dumb_create = dumb_create,
	.bo_free = bo_free,
	.fb_create = fb_create,
	.set_crtc = set_crtc,
	.dirty = dirty,
	.page_flip = page_flip,
	.cursor_width = GPU_CURSOR_SIZE, .cursor_height = GPU_CURSOR_SIZE,
	.cursor_set = cursor_set,
	.cursor_move = cursor_move,
	.detect = detect,
	.notify = notify,
	.ioctls = ioctls,
	.nioctls = sizeof(ioctls) / sizeof(ioctls[0]),
	.open = client_open,
	.close = client_close,
	.bo_open = bo_open,
	.bo_close = bo_close,
};

int main(void)
{
	openlog(NULL, 0, LOG_KERN);
	if (!virtio_find(VIRTIO_ID_GPU, &dev))
		return 0;               /* (nothing to drive) */
	int err = virtio_init(&dev, GPU_F_VIRGL | GPU_F_EDID);
	if (err == 0)
		err = virtio_queue(&dev, GPU_CONTROLQ, 64, &ctrlq);
	if (err == 0)
		err = virtio_queue(&dev, GPU_CURSORQ, 16, &cursorq);
	dma_res = pci_dma_resource(&dev.pci);
	cmd_buf = pci_dma_alloc(&dev.pci, CMD_SIZE, &cmd_pa);
	resp_buf = pci_dma_alloc(&dev.pci, RESP_SIZE, &resp_pa);
	cursor_buf = pci_dma_alloc(&dev.pci, sizeof(struct gpu_update_cursor), &cursor_pa);
	if (err || dma_res < 0 || !cmd_buf || !resp_buf || !cursor_buf) {
		syslog(LOG_ERR, "card0: cannot set the device up: %s",
		       strerror(err ? -err : ENOMEM));
		virtio_fail(&dev);
		return 1;
	}
	virtio_ready(&dev);
	if ((virgl = dev.features & GPU_F_VIRGL))
		capsets_init();
	pciinfo = (struct drm_inix_pciinfo){
		.bus = dev.pci.bus, .dev = dev.pci.dev, .func = dev.pci.fn,
		.revision_id = pci_read8(&dev.pci, 0x08),
		.vendor_id = dev.pci.vendor, .device_id = dev.pci.device,
		.subvendor_id = pci_read16(&dev.pci, 0x2c),
		.subdevice_id = pci_read16(&dev.pci, 0x2e),
	};

	nscanouts = virtio_config32(&dev, GPU_CONFIG_NUM_SCANOUTS);
	if (nscanouts > GPU_MAX_SCANOUTS)
		nscanouts = GPU_MAX_SCANOUTS;
	for (unsigned i = 0; i < nscanouts; i++) {
		struct drm_crtc *c = drm_add_crtc();
		struct drm_encoder *e = c ? drm_add_encoder(DRM_MODE_ENCODER_VIRTUAL, c) : NULL;
		struct drm_connector *conn = e ? drm_add_connector(DRM_MODE_CONNECTOR_VIRTUAL, e) :
					   NULL;
		if (!conn) {
			nscanouts = i;  /* (as many as libdrmsrv keeps) */
			break;
		}
		crtcs[i] = c;
		conns[i] = conn;
	}
	virtio_set_config32(&dev, GPU_CONFIG_EVENTS_CLEAR,
			    virtio_config32(&dev, GPU_CONFIG_EVENTS_READ));
	detect();
	/* (Polling, the host's display changes are seen when a program asks.) */
	if (dev.irq >= 0 && ((done = sys_endpoint_create()) < 0 ||
			     thread_create(interrupts, NULL, 16384) < 0)) {
		if (done >= 0)
			sys_handle_close(done);
		done = -1;
	}
	syslog(LOG_INFO, "card0: virtio GPU, %u scanout%s%s%s", nscanouts, nscanouts == 1 ? "" : "s",
	       virgl ? ", 3D (virgl)" : "", dev.irq < 0 ? ", polling" : "");
	drm_serve(&driver);
}
