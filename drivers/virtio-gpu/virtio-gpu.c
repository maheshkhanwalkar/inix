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
 * Commands go on the control queue one at a time, each waited for:
 * requests are served one at a time anyway (libdrmsrv).  A thread takes
 * the device's interrupt (one for everything): it wakes the command
 * waiting, and when the host's displays changed (its window was
 * resized, say), has notify look at them again, with the requests, and
 * tell the console (drm_hotplug).
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <drm/drm_fourcc.h>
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
#define RESP_SIZE       4096

static struct virtio_dev dev;
static struct virtq ctrlq;
static uint8_t *cmd_buf, *resp_buf;     /* DMA memory, for commands and responses */
static uint64_t cmd_pa, resp_pa;
static int dma_res;                     /* our PCI function's device resource */
static uint32_t next_resource = 1;
static int done = -1;                   /* the interrupt thread says on it: a command may be */

static unsigned nscanouts;
static struct drm_crtc *crtcs[GPU_MAX_SCANOUTS];
static struct drm_connector *conns[GPU_MAX_SCANOUTS];

/* A buffer's host resource. */
struct resource {
	uint32_t id;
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

/* The host's format for a buffer of ours (XRGB8888, little endian: B, G, R, X). */
static int dumb_create(struct drm_bo *bo)
{
	bo->pitch = bo->width * 4;      /* (the host takes rows as long as the resource is wide) */
	bo->size = ((uint64_t)bo->pitch * bo->height + 4095) & ~4095ull;
	size_t npages = bo->size / 4096;
	if (npages > MAX_ENTRIES)
		return -ENOMEM;
	struct resource *res = malloc(sizeof(*res));
	uint64_t *pages = malloc(npages * sizeof(*pages));
	long h = sys_memobj_create_dma(bo->size, dma_res);
	int err = -ENOMEM;
	if (!res || !pages || h < 0)
		goto fail;
	if (sys_memobj_pages(h, 0, pages, npages, dma_res) != (long)npages)
		goto fail;

	res->id = next_resource++;
	err = SIMPLE(struct gpu_resource_create_2d, .hdr.type = GPU_CMD_RESOURCE_CREATE_2D,
		     .resource_id = res->id, .format = GPU_FORMAT_B8G8R8X8_UNORM,
		     .width = bo->width, .height = bo->height);
	if (err)
		goto fail;

	/* Its pages, as runs of contiguous ones. */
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
	if ((err = command(sizeof(*a) + n * sizeof(*e), sizeof(struct gpu_hdr)))) {
		SIMPLE(struct gpu_resource_unref, .hdr.type = GPU_CMD_RESOURCE_UNREF,
		       .resource_id = res->id);
		goto fail;
	}
	free(pages);
	bo->memobj = h;
	bo->priv = res;
	return 0;
fail:
	if (h >= 0)
		sys_handle_close(h);
	free(pages);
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

/* --------------------------------------------------------- scanouts */

static int show(struct drm_crtc *c, struct drm_fb *fb, uint32_t x, uint32_t y, uint32_t w,
		uint32_t h)
{
	struct gpu_rect r = { x, y, w, h };
	int err = transfer(res_of(fb), r, fb->pitch);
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
		int err = transfer(res_of(fb), r, fb->pitch);
		if (!err)
			err = flush(res_of(fb), r);
		if (err)
			return err;
	}
	return 0;
}

static const struct drm_driver driver = {
	.name = "virtio_gpu", .desc = "virtio GPU", .date = "0",
	.major = 0, .minor = 1, .patchlevel = 0,
	.max_width = 8192, .max_height = 8192,
	.dumb_create = dumb_create,
	.bo_free = bo_free,
	.fb_create = fb_create,
	.set_crtc = set_crtc,
	.dirty = dirty,
	.page_flip = page_flip,
	.detect = detect,
	.notify = notify,
};

int main(void)
{
	openlog(NULL, 0, LOG_KERN);
	if (!virtio_find(VIRTIO_ID_GPU, &dev))
		return 0;               /* (nothing to drive) */
	int err = virtio_init(&dev, 0);
	if (err == 0)
		err = virtio_queue(&dev, GPU_CONTROLQ, 64, &ctrlq);
	dma_res = pci_dma_resource(&dev.pci);
	cmd_buf = pci_dma_alloc(&dev.pci, CMD_SIZE, &cmd_pa);
	resp_buf = pci_dma_alloc(&dev.pci, RESP_SIZE, &resp_pa);
	if (err || dma_res < 0 || !cmd_buf || !resp_buf) {
		syslog(LOG_ERR, "card0: cannot set the device up: %s",
		       strerror(err ? -err : ENOMEM));
		virtio_fail(&dev);
		return 1;
	}
	virtio_ready(&dev);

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
	syslog(LOG_INFO, "card0: virtio GPU, %u scanout%s%s", nscanouts, nscanouts == 1 ? "" : "s",
	       dev.irq < 0 ? ", polling" : "");
	drm_serve(&driver);
}
