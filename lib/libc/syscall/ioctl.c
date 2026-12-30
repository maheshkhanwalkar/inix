/*
 * ioctls over IPC (<inix/ioctl.h>): the table of what each request
 * carries beyond its struct, the client side, which sends the struct
 * with the arrays the driver is given and puts those it gives back
 * where the program's pointers say, and the driver's side, which takes
 * a request apart and packs its reply.  The table is here, in the C
 * library, so that drivers use the same one.
 *
 * The requests that go: DRM's and dma-buf's (graphics drivers,
 * <inix/drm.h>), evdev's (/dev/input), ALSA's (sound cards' control and
 * PCM devices, <sound/asound.h>).
 */
#include <asm/ioctl.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <drm/drm.h>
#include <drm/i915_drm.h>
#include <drm/virtgpu_drm.h>
#include <linux/dma-buf.h>
#include <sound/asound.h>
#include <inix/drm.h>
#include <inix/ioctl.h>
#include <inix/ipc.h>
#include <inix/proto.h>
#include <inix/sys.h>
#include "fd.h"
#include "lx.h"

#define ARRAY(type, p, n, sz, fl) \
	{ offsetof(type, p), offsetof(type, n), sz, fl }
#define IDS(type, p, n)  ARRAY(type, p, n, 4, IOC_OUT)
#define ONE(type, p, sz, fl) \
	{ offsetof(type, p), 1, sz, (fl) | IOC_FIXED }

static const struct ioc_desc table[] = {
	{ DRM_IOCTL_VERSION, 3, 0, {
		ARRAY(struct drm_version, name, name_len, 1, IOC_OUT | IOC_SIZE_T),
		ARRAY(struct drm_version, date, date_len, 1, IOC_OUT | IOC_SIZE_T),
		ARRAY(struct drm_version, desc, desc_len, 1, IOC_OUT | IOC_SIZE_T) } },
	{ DRM_IOCTL_GET_UNIQUE, 1, 0, {
		ARRAY(struct drm_unique, unique, unique_len, 1, IOC_OUT | IOC_SIZE_T) } },
	{ DRM_IOCTL_MODE_GETRESOURCES, 4, 0, {
		IDS(struct drm_mode_card_res, fb_id_ptr, count_fbs),
		IDS(struct drm_mode_card_res, crtc_id_ptr, count_crtcs),
		IDS(struct drm_mode_card_res, connector_id_ptr, count_connectors),
		IDS(struct drm_mode_card_res, encoder_id_ptr, count_encoders) } },
	{ DRM_IOCTL_MODE_SETCRTC, 1, 0, {
		ARRAY(struct drm_mode_crtc, set_connectors_ptr, count_connectors, 4, IOC_IN) } },
	{ DRM_IOCTL_MODE_GETGAMMA, 3, 0, {
		ARRAY(struct drm_mode_crtc_lut, red, gamma_size, 2, IOC_OUT),
		ARRAY(struct drm_mode_crtc_lut, green, gamma_size, 2, IOC_OUT),
		ARRAY(struct drm_mode_crtc_lut, blue, gamma_size, 2, IOC_OUT) } },
	{ DRM_IOCTL_MODE_SETGAMMA, 3, 0, {
		ARRAY(struct drm_mode_crtc_lut, red, gamma_size, 2, IOC_IN),
		ARRAY(struct drm_mode_crtc_lut, green, gamma_size, 2, IOC_IN),
		ARRAY(struct drm_mode_crtc_lut, blue, gamma_size, 2, IOC_IN) } },
	{ DRM_IOCTL_MODE_GETCONNECTOR, 4, 0, {
		IDS(struct drm_mode_get_connector, encoders_ptr, count_encoders),
		ARRAY(struct drm_mode_get_connector, modes_ptr, count_modes,
		      sizeof(struct drm_mode_modeinfo), IOC_OUT),
		IDS(struct drm_mode_get_connector, props_ptr, count_props),
		ARRAY(struct drm_mode_get_connector, prop_values_ptr, count_props, 8,
		      IOC_OUT) } },
	{ DRM_IOCTL_MODE_GETPROPERTY, 2, 0, {
		ARRAY(struct drm_mode_get_property, values_ptr, count_values, 8, IOC_OUT),
		ARRAY(struct drm_mode_get_property, enum_blob_ptr, count_enum_blobs,
		      sizeof(struct drm_mode_property_enum), IOC_OUT) } },
	{ DRM_IOCTL_MODE_GETPROPBLOB, 1, 0, {
		ARRAY(struct drm_mode_get_blob, data, length, 1, IOC_OUT) } },
	{ DRM_IOCTL_MODE_DIRTYFB, 1, 0, {
		ARRAY(struct drm_mode_fb_dirty_cmd, clips_ptr, num_clips,
		      sizeof(struct drm_clip_rect), IOC_IN) } },
	{ DRM_IOCTL_MODE_GETPLANERESOURCES, 1, 0, {
		IDS(struct drm_mode_get_plane_res, plane_id_ptr, count_planes) } },
	{ DRM_IOCTL_MODE_GETPLANE, 1, 0, {
		IDS(struct drm_mode_get_plane, format_type_ptr, count_format_types) } },
	{ DRM_IOCTL_MODE_OBJ_GETPROPERTIES, 2, 0, {
		IDS(struct drm_mode_obj_get_properties, props_ptr, count_props),
		ARRAY(struct drm_mode_obj_get_properties, prop_values_ptr, count_props, 8,
		      IOC_OUT) } },
	{ DRM_IOCTL_MODE_CREATEPROPBLOB, 1, 0, {
		ARRAY(struct drm_mode_create_blob, data, length, 1, IOC_IN) } },
	/* The properties of each object in turn: count_props[i] of them for objs[i]. */
	{ DRM_IOCTL_MODE_ATOMIC, 4, 0, {
		ARRAY(struct drm_mode_atomic, objs_ptr, count_objs, 4, IOC_IN),
		ARRAY(struct drm_mode_atomic, count_props_ptr, count_objs, 4, IOC_IN),
		{ offsetof(struct drm_mode_atomic, props_ptr), 1, 4, IOC_IN | IOC_SUM },
		{ offsetof(struct drm_mode_atomic, prop_values_ptr), 1, 8,
		  IOC_IN | IOC_SUM } } },

	/* Sync objects: their handles. */
	{ DRM_IOCTL_SYNCOBJ_WAIT, 1, 0, {
		ARRAY(struct drm_syncobj_wait, handles, count_handles, 4, IOC_IN) } },
	{ DRM_IOCTL_SYNCOBJ_RESET, 1, 0, {
		ARRAY(struct drm_syncobj_array, handles, count_handles, 4, IOC_IN) } },
	{ DRM_IOCTL_SYNCOBJ_SIGNAL, 1, 0, {
		ARRAY(struct drm_syncobj_array, handles, count_handles, 4, IOC_IN) } },

	/*
	 * i915's (drivers/i915).  EXECBUFFER2's fence array is in the
	 * cliprects' fields (with I915_EXEC_FENCE_ARRAY: else none).
	 */
	{ DRM_IOCTL_I915_GETPARAM, 1, 0, {
		ONE(struct drm_i915_getparam, value, 4, IOC_OUT) } },
	{ DRM_IOCTL_I915_GEM_EXECBUFFER2, 2, 0, {
		ARRAY(struct drm_i915_gem_execbuffer2, buffers_ptr, buffer_count,
		      sizeof(struct drm_i915_gem_exec_object2), IOC_IN),
		ARRAY(struct drm_i915_gem_execbuffer2, cliprects_ptr, num_cliprects,
		      sizeof(struct drm_i915_gem_exec_fence), IOC_IN) } },

	/* virtio-gpu's (drivers/virtio-gpu).  GETPARAM's value points at an int. */
	{ DRM_IOCTL_VIRTGPU_GETPARAM, 1, 0, {
		ONE(struct drm_virtgpu_getparam, value, 4, IOC_OUT) } },
	{ DRM_IOCTL_VIRTGPU_GET_CAPS, 1, 0, {
		ARRAY(struct drm_virtgpu_get_caps, addr, size, 1, IOC_OUT) } },
	{ DRM_IOCTL_VIRTGPU_EXECBUFFER, 2, 0, {
		ARRAY(struct drm_virtgpu_execbuffer, command, size, 1, IOC_IN),
		ARRAY(struct drm_virtgpu_execbuffer, bo_handles, num_bo_handles, 4,
		      IOC_IN) } },

	/*
	 * ALSA's.  The transfers' frames are the file's unit, which
	 * HW_PARAMS sets; WRITEI's result, and REWIND's and FORWARD's
	 * count, come back though they are _IOW; READI's struct and
	 * CHANNEL_INFO's, and PCM_NEXT_DEVICE's int, go though they are
	 * _IOR.  A TLV's data is its struct's tail.
	 */
	{ .request = SNDRV_PCM_IOCTL_HW_PARAMS, .flags = IOCD_UNIT },
	{ SNDRV_PCM_IOCTL_WRITEI_FRAMES, 1, IOCD_RETURN, {
		ARRAY(struct snd_xferi, buf, frames, 0, IOC_IN | IOC_SIZE_T | IOC_UNIT) } },
	{ SNDRV_PCM_IOCTL_READI_FRAMES, 1, IOCD_SEND, {
		ARRAY(struct snd_xferi, buf, frames, 0, IOC_OUT | IOC_SIZE_T | IOC_UNIT) } },
	{ .request = SNDRV_PCM_IOCTL_REWIND, .flags = IOCD_RETURN },
	{ .request = SNDRV_PCM_IOCTL_FORWARD, .flags = IOCD_RETURN },
	{ .request = SNDRV_PCM_IOCTL_CHANNEL_INFO, .flags = IOCD_SEND },
	{ .request = SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE, .flags = IOCD_SEND },
	{ SNDRV_CTL_IOCTL_ELEM_LIST, 1, 0, {
		ARRAY(struct snd_ctl_elem_list, pids, space, sizeof(struct snd_ctl_elem_id), IOC_OUT) } },
	{ SNDRV_CTL_IOCTL_TLV_READ, 1, 0, {
		{ 0, offsetof(struct snd_ctl_tlv, length), 1, IOC_OUT | IOC_TAIL } } },
	{ SNDRV_CTL_IOCTL_TLV_WRITE, 1, 0, {
		{ 0, offsetof(struct snd_ctl_tlv, length), 1, IOC_IN | IOC_TAIL } } },
	{ SNDRV_CTL_IOCTL_TLV_COMMAND, 1, 0, {
		{ 0, offsetof(struct snd_ctl_tlv, length), 1, IOC_IN | IOC_TAIL } } },
};

const struct ioc_desc *ioc_find(unsigned long request)
{
	for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++)
		if (table[i].request == (uint32_t)request)
			return &table[i];
	return NULL;
}

int ioc_sends(unsigned long request, const struct ioc_desc *d)
{
	return _IOC_SIZE(request) && ((_IOC_DIR(request) & _IOC_WRITE) || (d && (d->flags & IOCD_SEND)));
}

int ioc_returns(unsigned long request, const struct ioc_desc *d)
{
	return _IOC_SIZE(request) && ((_IOC_DIR(request) & _IOC_READ) || (d && (d->flags & IOCD_RETURN)));
}

long ioc_count(const struct ioc_desc *d, unsigned i, const void *arg, const void *const data[],
	       size_t unit)
{
	const struct ioc_array *a = &d->a[i];
	size_t size = ioc_elem_size(d, i, unit);
	uint64_t n = 0;

	if (size == 0)
		return -1;              /* (a frame, before the format is set) */
	if (a->flags & IOC_FIXED) {
		n = a->count;
	} else if (a->flags & IOC_SUM) {
		long m = ioc_count(d, a->count, arg, data, unit);
		const uint32_t *counts = data[a->count];
		if (m < 0 || (m > 0 && !counts))
			return -1;
		for (long j = 0; j < m; j++)
			n += counts[j];
	} else if (a->flags & IOC_SIZE_T) {
		size_t v;
		memcpy(&v, (const char *)arg + a->count, sizeof(v));
		n = v;
	} else {
		uint32_t v;
		memcpy(&v, (const char *)arg + a->count, sizeof(v));
		n = v;
	}
	return n > IPC_MAX_BULK / size ? -1 : (long)n;
}

void ioc_set_count(const struct ioc_desc *d, unsigned i, void *arg, size_t n)
{
	const struct ioc_array *a = &d->a[i];
	if (a->flags & (IOC_SUM | IOC_FIXED))
		return;
	if (a->flags & IOC_SIZE_T) {
		memcpy((char *)arg + a->count, &n, sizeof(n));
	} else {
		uint32_t v = n;
		memcpy((char *)arg + a->count, &v, sizeof(v));
	}
}

/* Where array i of the program's struct (size bytes at arg) is. */
static void *where(const struct ioc_desc *d, unsigned i, const void *arg, size_t size)
{
	uint64_t p;
	if (d->a[i].flags & IOC_TAIL)
		return (char *)arg + size;
	memcpy(&p, (const char *)arg + d->a[i].ptr, sizeof(p));
	return (void *)(uintptr_t)p;
}

/* ------------------------------------------------------------ the client */

/* Is req one of the device interfaces drivers serve: DRM's, dma-buf's, evdev's, ALSA's? */
bool ioc_device(unsigned long req)
{
	switch (_IOC_TYPE(req)) {
	case DRM_IOCTL_BASE:
	case DMA_BUF_BASE:
	case 'E':
	case 'A':               /* ALSA's PCM devices */
	case 'U':               /* ... and control devices */
		return true;
	default:
		return false;
	}
}

/*
 * A request to a driver: the struct at arg, and its arrays as the table
 * says, there and back.  Requests without an argument (_IO) send arg
 * itself, in w1.  PRIME's carry a file: a buffer's dma-buf, a file of
 * the driver's, made (HANDLE_TO_FD: a new descriptor of the handle the
 * reply moves) or given back (FD_TO_HANDLE: its handle goes with the
 * request).
 */
long ioc_ioctl(struct ofile *of, unsigned long req, void *arg)
{
	const struct ioc_desc *d = ioc_find(req);
	size_t size = _IOC_SIZE(req), slen = 0, rmax = 0, unit = of->ioc_unit;
	size_t head = d ? IOC_ALIGN(size) : size;       /* (where arrays start) */
	const void *data[IOC_MAX_ARRAYS] = { 0 };
	long count[IOC_MAX_ARRAYS] = { 0 };     /* each array's length, or room */
	char *sbuf = NULL, *rbuf = NULL;
	long r;

	if (of->type != OF_FILE)
		return -ENOTTY;
	if (ioc_sends(req, d))
		slen = head;
	if (ioc_returns(req, d))
		rmax = head;
	for (unsigned i = 0; d && i < d->narrays; i++) {
		data[i] = where(d, i, arg, size);
		count[i] = ioc_count(d, i, arg, data, unit);
		if ((d->a[i].flags & IOC_UNIT) && unit) {
			/* Frames: as many as fit (so may ALSA's transfers be: partly done). */
			size_t room = (IPC_MAX_BULK - head) / unit;
			if (count[i] < 0 || (size_t)count[i] > room)
				count[i] = room;
		}
		if (count[i] < 0)
			return unit || !(d->a[i].flags & IOC_UNIT) ? -E2BIG : -EBADFD;
		size_t len = IOC_ALIGN(count[i] * ioc_elem_size(d, i, unit));
		if (d->a[i].flags & IOC_IN) {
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
		for (size_t i = 0; d && i < d->narrays; i++)
			if (d->a[i].flags & IOC_UNIT)
				ioc_set_count(d, i, sbuf, count[i]);    /* (perhaps fewer) */
		for (size_t i = 0, at = head; d && i < d->narrays; i++) {
			if (!(d->a[i].flags & IOC_IN))
				continue;
			size_t len = count[i] * ioc_elem_size(d, i, unit);
			memcpy(sbuf + at, data[i], len);
			memset(sbuf + at + len, 0, IOC_ALIGN(len) - len);
			at += IOC_ALIGN(len);
		}
	}
	struct ipc_msg m = { .tag = FILE_IOCTL,
			     .w = { (uint32_t)req, size ? 0 : (uintptr_t)arg,
				    of_flags(of) & O_NONBLOCK ? IO_NOWAIT : 0 },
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
	 * that are not a device's say ENOTTY for any ioctl.)
	 */
	r = ipc_rpc(of->handle, &m);
	if (r >= 0 && d && (d->flags & IOCD_UNIT))
		of->ioc_unit = m.w[2];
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
			if (!(d->a[i].flags & IOC_OUT))
				continue;
			long now = ioc_count(d, i, arg, data, unit);
			size_t n = now < 0 || now > count[i] ? (size_t)count[i] : (size_t)now;
			size_t len = n * ioc_elem_size(d, i, unit);
			if (at + len > m.rlen) {
				r = -EIO;
				break;
			}
			if (data[i])
				memcpy((void *)data[i], rbuf + at, len);
			at += IOC_ALIGN(len);
		}
	}
out:
	of_put(given);
	free(sbuf);
	free(rbuf);
	return r;
}

/* ------------------------------------------------------------ the driver */

long ioc_unpack(struct ioc_req *io, const struct ipc_msg *req, const void *buf,
		size_t unit, char *outbuf, size_t outmax)
{
	unsigned long request = (uint32_t)req->w[0];
	size_t size = _IOC_SIZE(request);
	const char *in = buf;

	io->request = request;
	io->size = size;
	io->unit = unit;
	io->d = ioc_find(request);
	io->outbuf = outbuf;
	io->outmax = outmax;
	if (size > sizeof(io->arg))
		return -ENOTTY;
	memset(io->arg, 0, size);
	if (ioc_sends(request, io->d)) {
		if (req->rlen < size)
			return -EINVAL;
		memcpy(io->arg, in, size);
	}

	size_t head = io->d ? IOC_ALIGN(size) : size, at = head, out_at = head;
	for (unsigned a = 0; io->d && a < io->d->narrays; a++) {
		long n = ioc_count(io->d, a, io->arg, io->in, unit);
		if (n < 0)
			return unit || !(io->d->a[a].flags & IOC_UNIT) ? -E2BIG : -EBADFD;
		size_t len = IOC_ALIGN(n * ioc_elem_size(io->d, a, unit));
		io->len[a] = n;
		if (io->d->a[a].flags & IOC_IN) {
			if (at + len > req->rlen)
				return -EINVAL;
			io->in[a] = in + at;
			io->out[a] = NULL;
			at += len;
		} else {
			if (out_at + len > outmax)
				return -E2BIG;
			io->in[a] = NULL;
			io->out[a] = outbuf + out_at;
			out_at += len;
		}
	}
	return 0;
}

void ioc_put(struct ioc_req *io, unsigned i, const void *elems, size_t n)
{
	size_t room = (size_t)io->len[i] < n ? (size_t)io->len[i] : n;
	memcpy(io->out[i], elems, room * ioc_elem_size(io->d, i, io->unit));
	ioc_set_count(io->d, i, io->arg, n);
}

size_t ioc_pack(struct ioc_req *io)
{
	size_t size = io->size, head = io->d ? IOC_ALIGN(size) : size, out_at = head;

	if (!ioc_returns(io->request, io->d))
		return 0;
	memcpy(io->outbuf, io->arg, size);
	memset(io->outbuf + size, 0, head - size);
	for (unsigned a = 0; io->d && a < io->d->narrays; a++) {
		if (!(io->d->a[a].flags & IOC_OUT))
			continue;
		long now = ioc_count(io->d, a, io->arg, io->in, io->unit);
		size_t n = now < 0 || now > io->len[a] ? (size_t)io->len[a] : (size_t)now;
		size_t len = n * ioc_elem_size(io->d, a, io->unit);
		memmove(io->outbuf + out_at, io->out[a], len);
		memset(io->outbuf + out_at + len, 0, IOC_ALIGN(len) - len);
		out_at += IOC_ALIGN(len);
	}
	return out_at;
}
