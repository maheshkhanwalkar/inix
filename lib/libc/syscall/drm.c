/*
 * DRM's ioctls, carried over IPC to a graphics driver (<inix/drm.h>):
 * the table of the arrays each request points at, and the client side,
 * which sends the struct with the arrays the driver is given and puts
 * those it gives back where the program's pointers say.  The table is
 * here, in the C library, so that drivers (libdrmsrv) use the same one.
 */
#include <asm/ioctl.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <drm/drm.h>
#include <drm/i915_drm.h>
#include <drm/virtgpu_drm.h>
#include <inix/drm.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/sys.h>
#include "fd.h"
#include "lx.h"

#define ARRAY(type, p, n, sz, fl) \
	{ offsetof(type, p), offsetof(type, n), sz, fl }
#define IDS(type, p, n)  ARRAY(type, p, n, 4, DRM_IPC_OUT)
#define ONE(type, p, sz, fl) \
	{ offsetof(type, p), 1, sz, (fl) | DRM_IPC_FIXED }

static const struct drm_ipc_ioctl table[] = {
	{ DRM_IOCTL_VERSION, 3, {
		ARRAY(struct drm_version, name, name_len, 1, DRM_IPC_OUT | DRM_IPC_SIZE_T),
		ARRAY(struct drm_version, date, date_len, 1, DRM_IPC_OUT | DRM_IPC_SIZE_T),
		ARRAY(struct drm_version, desc, desc_len, 1, DRM_IPC_OUT | DRM_IPC_SIZE_T) } },
	{ DRM_IOCTL_GET_UNIQUE, 1, {
		ARRAY(struct drm_unique, unique, unique_len, 1, DRM_IPC_OUT | DRM_IPC_SIZE_T) } },
	{ DRM_IOCTL_MODE_GETRESOURCES, 4, {
		IDS(struct drm_mode_card_res, fb_id_ptr, count_fbs),
		IDS(struct drm_mode_card_res, crtc_id_ptr, count_crtcs),
		IDS(struct drm_mode_card_res, connector_id_ptr, count_connectors),
		IDS(struct drm_mode_card_res, encoder_id_ptr, count_encoders) } },
	{ DRM_IOCTL_MODE_SETCRTC, 1, {
		ARRAY(struct drm_mode_crtc, set_connectors_ptr, count_connectors, 4, DRM_IPC_IN) } },
	{ DRM_IOCTL_MODE_GETGAMMA, 3, {
		ARRAY(struct drm_mode_crtc_lut, red, gamma_size, 2, DRM_IPC_OUT),
		ARRAY(struct drm_mode_crtc_lut, green, gamma_size, 2, DRM_IPC_OUT),
		ARRAY(struct drm_mode_crtc_lut, blue, gamma_size, 2, DRM_IPC_OUT) } },
	{ DRM_IOCTL_MODE_SETGAMMA, 3, {
		ARRAY(struct drm_mode_crtc_lut, red, gamma_size, 2, DRM_IPC_IN),
		ARRAY(struct drm_mode_crtc_lut, green, gamma_size, 2, DRM_IPC_IN),
		ARRAY(struct drm_mode_crtc_lut, blue, gamma_size, 2, DRM_IPC_IN) } },
	{ DRM_IOCTL_MODE_GETCONNECTOR, 4, {
		IDS(struct drm_mode_get_connector, encoders_ptr, count_encoders),
		ARRAY(struct drm_mode_get_connector, modes_ptr, count_modes,
		      sizeof(struct drm_mode_modeinfo), DRM_IPC_OUT),
		IDS(struct drm_mode_get_connector, props_ptr, count_props),
		ARRAY(struct drm_mode_get_connector, prop_values_ptr, count_props, 8,
		      DRM_IPC_OUT) } },
	{ DRM_IOCTL_MODE_GETPROPERTY, 2, {
		ARRAY(struct drm_mode_get_property, values_ptr, count_values, 8, DRM_IPC_OUT),
		ARRAY(struct drm_mode_get_property, enum_blob_ptr, count_enum_blobs,
		      sizeof(struct drm_mode_property_enum), DRM_IPC_OUT) } },
	{ DRM_IOCTL_MODE_GETPROPBLOB, 1, {
		ARRAY(struct drm_mode_get_blob, data, length, 1, DRM_IPC_OUT) } },
	{ DRM_IOCTL_MODE_DIRTYFB, 1, {
		ARRAY(struct drm_mode_fb_dirty_cmd, clips_ptr, num_clips,
		      sizeof(struct drm_clip_rect), DRM_IPC_IN) } },
	{ DRM_IOCTL_MODE_GETPLANERESOURCES, 1, {
		IDS(struct drm_mode_get_plane_res, plane_id_ptr, count_planes) } },
	{ DRM_IOCTL_MODE_GETPLANE, 1, {
		IDS(struct drm_mode_get_plane, format_type_ptr, count_format_types) } },
	{ DRM_IOCTL_MODE_OBJ_GETPROPERTIES, 2, {
		IDS(struct drm_mode_obj_get_properties, props_ptr, count_props),
		ARRAY(struct drm_mode_obj_get_properties, prop_values_ptr, count_props, 8,
		      DRM_IPC_OUT) } },
	{ DRM_IOCTL_MODE_CREATEPROPBLOB, 1, {
		ARRAY(struct drm_mode_create_blob, data, length, 1, DRM_IPC_IN) } },
	/* The properties of each object in turn: count_props[i] of them for objs[i]. */
	{ DRM_IOCTL_MODE_ATOMIC, 4, {
		ARRAY(struct drm_mode_atomic, objs_ptr, count_objs, 4, DRM_IPC_IN),
		ARRAY(struct drm_mode_atomic, count_props_ptr, count_objs, 4, DRM_IPC_IN),
		{ offsetof(struct drm_mode_atomic, props_ptr), 1, 4, DRM_IPC_IN | DRM_IPC_SUM },
		{ offsetof(struct drm_mode_atomic, prop_values_ptr), 1, 8,
		  DRM_IPC_IN | DRM_IPC_SUM } } },

	/* Sync objects: their handles. */
	{ DRM_IOCTL_SYNCOBJ_WAIT, 1, {
		ARRAY(struct drm_syncobj_wait, handles, count_handles, 4, DRM_IPC_IN) } },
	{ DRM_IOCTL_SYNCOBJ_RESET, 1, {
		ARRAY(struct drm_syncobj_array, handles, count_handles, 4, DRM_IPC_IN) } },
	{ DRM_IOCTL_SYNCOBJ_SIGNAL, 1, {
		ARRAY(struct drm_syncobj_array, handles, count_handles, 4, DRM_IPC_IN) } },

	/*
	 * i915's (drivers/i915).  EXECBUFFER2's fence array is in the
	 * cliprects' fields (with I915_EXEC_FENCE_ARRAY: else none).
	 */
	{ DRM_IOCTL_I915_GETPARAM, 1, {
		ONE(struct drm_i915_getparam, value, 4, DRM_IPC_OUT) } },
	{ DRM_IOCTL_I915_GEM_EXECBUFFER2, 2, {
		ARRAY(struct drm_i915_gem_execbuffer2, buffers_ptr, buffer_count,
		      sizeof(struct drm_i915_gem_exec_object2), DRM_IPC_IN),
		ARRAY(struct drm_i915_gem_execbuffer2, cliprects_ptr, num_cliprects,
		      sizeof(struct drm_i915_gem_exec_fence), DRM_IPC_IN) } },

	/* virtio-gpu's (drivers/virtio-gpu).  GETPARAM's value points at an int. */
	{ DRM_IOCTL_VIRTGPU_GETPARAM, 1, {
		ONE(struct drm_virtgpu_getparam, value, 4, DRM_IPC_OUT) } },
	{ DRM_IOCTL_VIRTGPU_GET_CAPS, 1, {
		ARRAY(struct drm_virtgpu_get_caps, addr, size, 1, DRM_IPC_OUT) } },
	{ DRM_IOCTL_VIRTGPU_EXECBUFFER, 2, {
		ARRAY(struct drm_virtgpu_execbuffer, command, size, 1, DRM_IPC_IN),
		ARRAY(struct drm_virtgpu_execbuffer, bo_handles, num_bo_handles, 4,
		      DRM_IPC_IN) } },
};

const struct drm_ipc_ioctl *drm_ipc_find(unsigned long request)
{
	for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++)
		if (table[i].request == (uint32_t)request)
			return &table[i];
	return NULL;
}

long drm_ipc_count(const struct drm_ipc_ioctl *d, unsigned i, const void *arg,
		   const void *const data[])
{
	const struct drm_ipc_array *a = &d->a[i];
	uint64_t n = 0;

	if (a->flags & DRM_IPC_FIXED) {
		n = a->count;
	} else if (a->flags & DRM_IPC_SUM) {
		long m = drm_ipc_count(d, a->count, arg, data);
		const uint32_t *counts = data[a->count];
		if (m < 0 || (m > 0 && !counts))
			return -1;
		for (long j = 0; j < m; j++)
			n += counts[j];
	} else if (a->flags & DRM_IPC_SIZE_T) {
		size_t v;
		memcpy(&v, (const char *)arg + a->count, sizeof(v));
		n = v;
	} else {
		uint32_t v;
		memcpy(&v, (const char *)arg + a->count, sizeof(v));
		n = v;
	}
	return n > IPC_MAX_BULK / a->size ? -1 : (long)n;
}

void drm_ipc_set_count(const struct drm_ipc_ioctl *d, unsigned i, void *arg, size_t n)
{
	const struct drm_ipc_array *a = &d->a[i];
	if (a->flags & (DRM_IPC_SUM | DRM_IPC_FIXED))
		return;
	if (a->flags & DRM_IPC_SIZE_T) {
		memcpy((char *)arg + a->count, &n, sizeof(n));
	} else {
		uint32_t v = n;
		memcpy((char *)arg + a->count, &v, sizeof(v));
	}
}

/* Where array i of the program's struct points. */
static void *pointer(const struct drm_ipc_ioctl *d, unsigned i, const void *arg)
{
	uint64_t p;
	memcpy(&p, (const char *)arg + d->a[i].ptr, sizeof(p));
	return (void *)(uintptr_t)p;
}

/*
 * A request to a graphics driver: the struct at arg, and its arrays as
 * the table says, there and back.  (An input device's, evdev's, is
 * taken the same way: a struct, or bytes, of _IOC_SIZE, without arrays.)  Requests without an argument (_IO)
 * send arg itself, in w1.  PRIME's carry a file: a buffer's dma-buf, a
 * file of the driver's, made (HANDLE_TO_FD: a new descriptor of the
 * handle the reply moves) or given back (FD_TO_HANDLE: its handle goes
 * with the request).  A dma-buf's own requests (DMA_BUF_IOCTL_SYNC) go
 * the same way.
 */
long drm_ioctl(struct ofile *of, unsigned long req, void *arg)
{
	const struct drm_ipc_ioctl *d = drm_ipc_find(req);
	size_t size = _IOC_SIZE(req), slen = 0, rmax = 0;
	size_t head = d ? DRM_IPC_ALIGN(size) : size;     /* (where arrays start) */
	unsigned dir = _IOC_DIR(req);
	const void *data[DRM_IPC_MAX_ARRAYS] = { 0 };
	long count[DRM_IPC_MAX_ARRAYS] = { 0 };     /* each array's length, or room */
	char *sbuf = NULL, *rbuf = NULL;
	long r;

	if (of->type != OF_FILE)
		return -ENOTTY;
	if (size && (dir & _IOC_WRITE))
		slen = head;
	if (size && (dir & _IOC_READ))
		rmax = head;
	for (unsigned i = 0; d && i < d->narrays; i++) {
		data[i] = pointer(d, i, arg);
		if ((count[i] = drm_ipc_count(d, i, arg, data)) < 0)
			return -E2BIG;
		size_t len = DRM_IPC_ALIGN(count[i] * d->a[i].size);
		if (d->a[i].flags & DRM_IPC_IN) {
			if (count[i] && !data[i])
				return -EFAULT;
			slen += len;
		} else {
			rmax += len;
		}
	}
	if (slen > IPC_MAX_BULK || rmax > IPC_MAX_BULK)
		return -E2BIG;
	if ((slen && !(sbuf = malloc(slen))) || (rmax && !(rbuf = malloc(rmax)))) {
		free(sbuf);
		return -ENOMEM;
	}

	/* The struct, then the arrays going to the driver. */
	if (slen) {
		memcpy(sbuf, arg, size);
		memset(sbuf + size, 0, head - size);
		for (size_t i = 0, at = head; d && i < d->narrays; i++) {
			if (!(d->a[i].flags & DRM_IPC_IN))
				continue;
			size_t len = count[i] * d->a[i].size;
			memcpy(sbuf + at, data[i], len);
			memset(sbuf + at + len, 0, DRM_IPC_ALIGN(len) - len);
			at += DRM_IPC_ALIGN(len);
		}
	}
	struct ipc_msg m = { .tag = FILE_IOCTL, .w = { (uint32_t)req, size ? 0 : (uintptr_t)arg },
			     .sbuf = sbuf, .slen = slen, .rbuf = rbuf, .rmax = rmax };
	struct ofile *given = NULL;
	if (req == DRM_IOCTL_PRIME_FD_TO_HANDLE) {
		given = fd_get(((struct drm_prime_handle *)arg)->fd);
		if (!given || given->type != OF_FILE) {
			r = -EBADF;
			goto out;
		}
		m.tag |= IPC_TAG_HANDLE;        /* (a copy goes) */
		m.w[3] = given->handle;
	}
	/*
	 * (ENOSYS is the driver's, as Linux's: no gamma ramp, say.  Files
	 * that are not a graphics card's say ENOTTY for any ioctl.)
	 */
	r = ipc_rpc(of->handle, &m);
	if (r >= 0 && (m.tag & IPC_TAG_HANDLE)) {
		int h = m.w[3];
		struct drm_prime_handle *p = (void *)rbuf;
		struct ofile *made = req == DRM_IOCTL_PRIME_HANDLE_TO_FD && m.rlen >= size ?
			of_new(OF_FILE, h, p->flags & DRM_RDWR ? O_RDWR : O_RDONLY) : NULL;
		if (!made) {
			sys_handle_close(h);
			r = -ENOMEM;
		} else if ((p->fd = fd_install(made, 0, p->flags & DRM_CLOEXEC)) < 0) {
			r = p->fd;
		}
	}

	/* The struct back, then the arrays given back, as many as there is room for. */
	if (r >= 0 && rmax) {
		if (m.rlen < size) {
			r = -EIO;
			goto out;
		}
		memcpy(arg, rbuf, size);
		size_t at = head;
		for (size_t i = 0; d && i < d->narrays; i++) {
			if (!(d->a[i].flags & DRM_IPC_OUT))
				continue;
			long now = drm_ipc_count(d, i, arg, data);
			size_t n = now < 0 || now > count[i] ? (size_t)count[i] : (size_t)now;
			size_t len = n * d->a[i].size;
			if (at + len > m.rlen) {
				r = -EIO;
				break;
			}
			if (data[i])
				memcpy((void *)data[i], rbuf + at, len);
			at += DRM_IPC_ALIGN(len);
		}
	}
out:
	of_put(given);
	free(sbuf);
	free(rbuf);
	return r;
}
