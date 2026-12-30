/*
 * libdrmsrv: the common part of graphics drivers, which serve Linux's
 * DRM interface (contrib/drm) over IPC (<inix/drm.h>), as Linux's DRM
 * core does for its drivers (share/doc/drivers.md, 17.9).
 *
 * A driver describes its hardware as DRM's mode objects: CRTCs (each a
 * scanout, which shows a framebuffer in a mode, with its primary
 * plane), encoders and connectors (the outputs, with the modes the
 * monitor takes).  It gives the operations below, and drm_serve does
 * the rest: it serves /dev/dri/card0 as a file system (libfs, with its
 * device operations), each open of it a client with buffers of its own
 * (GEM handles), framebuffers, and the events it reads (page flips);
 * and /dev/dri/renderD128, the render node, whose clients may make and
 * use buffers and the driver's own requests, but not set modes;
 * the master, the one client that may set modes (the first to open for
 * writing, or SET_MASTER when there is none), and the console's clients, which may
 * while there is none (<inix/drm.h>); the properties; and mmap of
 * buffers (FILE_MAP).  Requests are served one at a time.
 *
 * What is done: dumb buffers, framebuffers of one plane (XRGB8888 and
 * ARGB8888), legacy mode setting (SETCRTC, PAGE_FLIP, DIRTYFB),
 * universal planes (a primary plane for each CRTC, a cursor plane if
 * the driver has cursors, and their "type"), and DPMS; vertical blanks
 * (each CRTC counts them): page flips' events come at the next, and
 * WAIT_VBLANK, CRTC_GET_SEQUENCE and CRTC_QUEUE_SEQUENCE; cursors
 * (CURSOR, CURSOR2); PRIME (a buffer as a file, a dma-buf, which other
 * clients, of this process or another, take a handle of); and the
 * driver's own requests (Linux's, for its driver), which the driver
 * serves with the helpers below.  Not yet: atomic mode setting, gamma,
 * overlay planes, buffers shared between devices.
 *
 * Vertical blanks are the device's, for a driver that is interrupted at
 * each (vblank_irq: it calls drm_vblank); for the others, a virtual
 * GPU's, they are the mode's, kept by the clock from when it was set.
 */
#ifndef _INIX_DRMSRV_H_
#define _INIX_DRMSRV_H_

#include <stdbool.h>
#include <stdint.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <inix/drm.h>
#include <inix/ioctl.h>

#define DRM_MAX_MODES   64              /* a connector's */

/* A plane's "type" property (Linux's values, which are not in its interface headers). */
#define DRM_PLANE_TYPE_OVERLAY  0
#define DRM_PLANE_TYPE_PRIMARY  1
#define DRM_PLANE_TYPE_CURSOR   2

/* A buffer (GEM object): memory the device reaches, which clients map. */
struct drm_bo {
	unsigned refs;          /* handles to it, and framebuffers of it */
	int memobj;             /* its memory: a DMA memory object, the driver's */
	uint64_t size;
	uint32_t width, height, bpp, pitch;     /* a dumb buffer's */
	uint64_t offset;        /* where clients mmap it (DRM_IOCTL_MODE_MAP_DUMB) */
	void *priv;             /* the driver's */
};

struct drm_file;

struct drm_fb {
	uint32_t id;
	struct drm_file *owner;
	struct drm_bo *bo;
	uint32_t width, height, format, pitch, offset;
	void *priv;             /* the driver's */
};

struct drm_plane {
	uint32_t id;                    /* (0: there is none: a cursor the driver has not) */
	uint32_t type;                  /* DRM_PLANE_TYPE_* */
	struct drm_crtc *home;          /* the CRTC it belongs to */
	struct drm_crtc *crtc;          /* where it is shown, and what: */
	struct drm_fb *fb;
};

struct drm_crtc {
	uint32_t id;
	unsigned index;
	struct drm_plane primary;
	struct drm_plane cursor;        /* (shown: crtc set; fb is always NULL) */
	uint32_t x, y;                  /* of the framebuffer, at the top left */
	bool active;
	struct drm_mode_modeinfo mode;
	struct drm_connector *connector;
	void *priv;             /* the driver's */
};

struct drm_encoder {
	uint32_t id, type;
	struct drm_crtc *crtc;          /* the CRTC it is fed by, and can be */
};

struct drm_connector {
	uint32_t id, type, type_id;
	struct drm_encoder *encoder;
	bool connected;
	uint32_t mm_width, mm_height;
	struct drm_mode_modeinfo modes[DRM_MAX_MODES];  /* the preferred first */
	unsigned nmodes;
	uint64_t dpms;                  /* DRM_MODE_DPMS_* */
	uint32_t edid_blob;             /* its "EDID" property (0: none; drm_connector_edid) */
	uint32_t user_w, user_h, user_hz;       /* the mode a user chose (0: none; USERDEF) */
	void *priv;             /* the driver's */
};

/*
 * A request, as its function sees it: the struct (arg), and the arrays
 * the C library's table says it has (<inix/ioctl.h>): those given (in[i],
 * len[i] elements), and room for those given back (out[i], len[i]
 * elements; see drm_req_put).
 */
struct drm_req {
	struct drm_file *file;
	uint64_t token;                 /* the request's, for one put aside (SERVER_DEFER) */
	void *arg;
	int handle;                     /* the handle the request carried (-1: none) */
	int reply_handle;               /* one for the reply to move to the client (-1) */
	const struct ioc_desc *d;       /* (as io->d of <inix/ioctl.h>: these are its) */
	const void *in[IOC_MAX_ARRAYS];
	void *out[IOC_MAX_ARRAYS];
	long len[IOC_MAX_ARRAYS];
};

/* Give array i back: n elements, as many as there is room for, and the length n. */
void drm_req_put(struct drm_req *r, unsigned i, const void *elems, size_t n);

#define DRM_REQ_MASTER  0x1     /* the master's alone */
#define DRM_REQ_RENDER  0x2     /* the render node's clients' too */

/* A request of the driver's own (DRM_COMMAND_BASE ...): 0, or -errno. */
struct drm_driver_ioctl {
	uint32_t request;
	long (*fn)(struct drm_req *r);
	unsigned flags;         /* DRM_REQ_* */
};

struct drm_driver {
	const char *name, *desc, *date;         /* DRM_IOCTL_VERSION's */
	int major, minor, patchlevel;
	const struct drm_inix_pciinfo *pci;     /* the card's PCI function (NULL: not PCI) */
	uint32_t max_width, max_height;         /* of a framebuffer */

	/*
	 * A dumb buffer, bo->width by bo->height at bo->bpp bits a pixel:
	 * set its pitch, size and memobj (a DMA memory object: the device
	 * reaches it), and priv.  0 or -errno.
	 */
	int (*dumb_create)(struct drm_bo *bo);
	void (*bo_free)(struct drm_bo *bo);     /* the last reference went */

	/* Optional: a framebuffer is made of a buffer, and goes. */
	int (*fb_create)(struct drm_fb *fb);
	void (*fb_free)(struct drm_fb *fb);

	/*
	 * Show fb on crtc from (x, y) in mode, out of connector; fb NULL:
	 * show nothing (the others too are NULL).  0 or -errno.
	 */
	int (*set_crtc)(struct drm_crtc *crtc, struct drm_fb *fb, uint32_t x, uint32_t y,
			const struct drm_mode_modeinfo *mode, struct drm_connector *connector);
	/* What is drawn in fb changed, in the clips (n 0: anywhere): show it. */
	int (*dirty)(struct drm_fb *fb, const struct drm_clip_rect *clips, unsigned n);
	/*
	 * Show fb on crtc instead of what is there (as big, the same
	 * format).  0, -errno, or DRM_FLIP_LATER: it is shown once what
	 * draws it is done (a GPU's work), and the driver calls
	 * drm_flip_shown then; or not at all, if set_crtc comes first.
	 */
	int (*page_flip)(struct drm_crtc *crtc, struct drm_fb *fb);
	/*
	 * The device interrupts at each vertical blank, and the driver
	 * calls drm_vblank then.  If not, libdrmsrv keeps them by the
	 * mode's timings.
	 */
	bool vblank_irq;
	/*
	 * Optional: the cursor, at most cursor_width by cursor_height.
	 * Show bo's top left w by h (ARGB8888, bo->pitch apart) on crtc,
	 * with its hotspot at (hot_x, hot_y) of it (bo NULL: none); the
	 * buffer is kept (a reference) as long as it is shown.  Move its
	 * top left to (x, y) of the CRTC's display (as Linux's CURSOR has
	 * it; either may be off it).  set is called again for the same
	 * buffer when what is drawn in it changed.
	 */
	uint32_t cursor_width, cursor_height;
	int (*cursor_set)(struct drm_crtc *crtc, struct drm_bo *bo, uint32_t w, uint32_t h,
			  int32_t hot_x, int32_t hot_y);
	int (*cursor_move)(struct drm_crtc *crtc, int32_t x, int32_t y);
	/*
	 * Optional: connector's backlight: its brightness, *level of *max;
	 * with set, made *level first (at most *max).  0, or -ENODEV if it
	 * has none (DRM_IOCTL_INIX_BACKLIGHT).
	 */
	int (*backlight)(struct drm_connector *c, bool set, uint32_t *level, uint32_t *max);
	/* Optional: look at the connectors again (connected, modes). */
	void (*detect)(void);
	/*
	 * Optional: drm_notify was called, by a thread of the driver's own
	 * (which waits for the device's interrupts, say).  Called with the
	 * requests, as one, so it may do what requests do.
	 */
	void (*notify)(void);

	/* Optional: its own requests. */
	const struct drm_driver_ioctl *ioctls;
	unsigned nioctls;
	/*
	 * Optional: a client came (open of card0 or the render node; 0 or
	 * -errno), or went, after its buffers (its references to them).
	 */
	int (*open)(struct drm_file *f);
	void (*close)(struct drm_file *f);
	/*
	 * Optional: f has a handle for bo now (made, or a dma-buf's taken:
	 * 0 or -errno), or no longer.
	 */
	int (*bo_open)(struct drm_file *f, struct drm_bo *bo);
	void (*bo_close)(struct drm_file *f, struct drm_bo *bo);
};

/* The driver's own, for each client. */
void *drm_file_priv(struct drm_file *f);
void drm_file_set_priv(struct drm_file *f, void *priv);

/*
 * Buffers of the driver's making (its own requests'): a new one (one
 * reference, its mmap offset set, no memory yet: memobj -1), freed with
 * bo_free when the last reference goes; a handle for it in f's table,
 * taking the reference given (0 if out of memory, or bo_open failed);
 * the buffer of f's handle (NULL if none).
 */
struct drm_bo *drm_bo_new(void);
uint32_t drm_bo_handle(struct drm_file *f, struct drm_bo *bo);
struct drm_bo *drm_bo_lookup(struct drm_file *f, uint32_t handle);
void drm_bo_put(struct drm_bo *bo);

/*
 * The mode objects, made before drm_serve: a CRTC (with its primary
 * plane), an encoder fed by it, and a connector out of the encoder
 * (DRM_MODE_CONNECTOR_*, numbered 1, 2, ... by type).
 */
struct drm_crtc *drm_add_crtc(void);
struct drm_encoder *drm_add_encoder(uint32_t type, struct drm_crtc *crtc);
struct drm_connector *drm_add_connector(uint32_t type, struct drm_encoder *encoder);

/*
 * The connector's modes: the preferred one, w by h at 60 Hz, then the
 * usual ones smaller than it.  (For a display that takes any size, as a
 * virtual machine's does.)
 */
void drm_connector_modes(struct drm_connector *c, uint32_t w, uint32_t h);

/*
 * What a display says of itself (its EDID: edid.c): who made it, its
 * name, its size, and its modes, the preferred first (the display's
 * own), then the biggest and the fastest.  0, or -EINVAL if it is not
 * an EDID (or says no mode).
 */
struct drm_edid {
	char maker[4];                  /* three letters (PNP's), as "DEL" */
	uint16_t product;
	char name[14];                  /* ("" if it has none) */
	uint32_t mm_width, mm_height;
	unsigned nmodes;
	struct drm_mode_modeinfo modes[DRM_MAX_MODES];
};
int drm_edid_parse(const void *edid, size_t len, struct drm_edid *e);

/*
 * The connector's display said this of itself: its modes and size are
 * the EDID's, which is its "EDID" property (as Linux's: desktops tell
 * monitors apart by it).  0, or -EINVAL (nothing changed).  NULL: none
 * (the display went).
 */
int drm_connector_edid(struct drm_connector *c, const void *edid, size_t len);

/* A mode of w by h at refresh Hz, with the timings of VESA's CVT, reduced blanking. */
void drm_mode_make(struct drm_mode_modeinfo *m, uint32_t w, uint32_t h, uint32_t refresh);

/* The connectors changed (connected, modes): tell the console's clients. */
void drm_hotplug(void);

#define DRM_FLIP_LATER  1               /* (page_flip's) */

/* The flip page_flip put off (DRM_FLIP_LATER) is shown now: from notify (or a request). */
void drm_flip_shown(struct drm_crtc *crtc);

/* Have the driver's notify called (above): from any thread. */
void drm_notify(void);

/*
 * A vertical blank on crtc, at ns (sys_clock): for a driver with
 * vblank_irq, from notify (or a request), once for each.
 */
void drm_vblank(struct drm_crtc *crtc, uint64_t ns);

/*
 * Serve /dev/dri, the directory with card0 and renderD128 in it, as a
 * file system for whoever started us to mount (announced to it, as a
 * server is).
 */
void drm_serve(const struct drm_driver *d) __attribute__((noreturn));

#endif
