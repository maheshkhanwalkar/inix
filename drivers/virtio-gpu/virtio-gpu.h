/*
 * The virtio GPU's commands (the virtio specification, section 5.7):
 * its 2D part, and the 3D one (virgl: VIRTIO_GPU_F_VIRGL).  Little
 * endian, as we are.
 */
#ifndef _VIRTIO_GPU_H_
#define _VIRTIO_GPU_H_

#include <stdint.h>

#define GPU_CONTROLQ            0
#define GPU_CURSORQ             1
#define GPU_CURSOR_SIZE         64      /* a cursor's resource: 64 by 64, always */
#define GPU_MAX_SCANOUTS        16

/* The device's configuration. */
#define GPU_CONFIG_EVENTS_READ  0x00
#define GPU_CONFIG_EVENTS_CLEAR 0x04
#define  GPU_EVENT_DISPLAY      0x1     /* the host's displays changed */
#define GPU_CONFIG_NUM_SCANOUTS 0x08
#define GPU_CONFIG_NUM_CAPSETS  0x0c

#define GPU_F_VIRGL             (1ull << 0)     /* 3D: virgl's contexts and commands */
#define GPU_F_EDID              (1ull << 1)     /* each scanout's EDID (GET_EDID) */
#define GPU_FLAG_FENCE          0x1

enum {
	GPU_CMD_GET_DISPLAY_INFO = 0x0100,
	GPU_CMD_RESOURCE_CREATE_2D,
	GPU_CMD_RESOURCE_UNREF,
	GPU_CMD_SET_SCANOUT,
	GPU_CMD_RESOURCE_FLUSH,
	GPU_CMD_TRANSFER_TO_HOST_2D,
	GPU_CMD_RESOURCE_ATTACH_BACKING,
	GPU_CMD_RESOURCE_DETACH_BACKING,
	GPU_CMD_GET_CAPSET_INFO,
	GPU_CMD_GET_CAPSET,
	GPU_CMD_GET_EDID,

	GPU_CMD_CTX_CREATE = 0x0200,
	GPU_CMD_CTX_DESTROY,
	GPU_CMD_CTX_ATTACH_RESOURCE,
	GPU_CMD_CTX_DETACH_RESOURCE,
	GPU_CMD_RESOURCE_CREATE_3D,
	GPU_CMD_TRANSFER_TO_HOST_3D,
	GPU_CMD_TRANSFER_FROM_HOST_3D,
	GPU_CMD_SUBMIT_3D,

	GPU_CMD_UPDATE_CURSOR = 0x0300, /* (the cursor queue's) */
	GPU_CMD_MOVE_CURSOR,

	GPU_RESP_OK_NODATA = 0x1100,
	GPU_RESP_OK_DISPLAY_INFO,
	GPU_RESP_OK_CAPSET_INFO,
	GPU_RESP_OK_CAPSET,
	GPU_RESP_OK_EDID,
	GPU_RESP_ERR_UNSPEC = 0x1200,
};

#define GPU_FORMAT_B8G8R8A8_UNORM 1     /* (ARGB8888, little endian) */
#define GPU_FORMAT_B8G8R8X8_UNORM 2

struct gpu_hdr {
	uint32_t type;
	uint32_t flags;
	uint64_t fence_id;
	uint32_t ctx_id;
	uint8_t ring_idx;
	uint8_t padding[3];
};

struct gpu_get_edid {
	struct gpu_hdr hdr;
	uint32_t scanout;
	uint32_t padding;
};

struct gpu_resp_edid {
	struct gpu_hdr hdr;
	uint32_t size;
	uint32_t padding;
	uint8_t edid[1024];
};

struct gpu_rect {
	uint32_t x, y, width, height;
};

struct gpu_display_one {
	struct gpu_rect r;
	uint32_t enabled;
	uint32_t flags;
};

struct gpu_resp_display_info {
	struct gpu_hdr hdr;
	struct gpu_display_one pmodes[GPU_MAX_SCANOUTS];
};

struct gpu_resource_create_2d {
	struct gpu_hdr hdr;
	uint32_t resource_id;
	uint32_t format;
	uint32_t width, height;
};

struct gpu_resource_unref {
	struct gpu_hdr hdr;
	uint32_t resource_id;
	uint32_t padding;
};

struct gpu_set_scanout {
	struct gpu_hdr hdr;
	struct gpu_rect r;
	uint32_t scanout_id;
	uint32_t resource_id;
};

struct gpu_resource_flush {
	struct gpu_hdr hdr;
	struct gpu_rect r;
	uint32_t resource_id;
	uint32_t padding;
};

struct gpu_transfer_to_host_2d {
	struct gpu_hdr hdr;
	struct gpu_rect r;
	uint64_t offset;                /* in the backing, of the rectangle's first pixel */
	uint32_t resource_id;
	uint32_t padding;
};

/* The cursor: shown on a scanout at (x, y) (UPDATE), or moved there (MOVE). */
struct gpu_cursor_pos {
	uint32_t scanout_id;
	uint32_t x, y;
	uint32_t padding;
};

struct gpu_update_cursor {
	struct gpu_hdr hdr;
	struct gpu_cursor_pos pos;
	uint32_t resource_id;           /* 0: none */
	uint32_t hot_x, hot_y;
	uint32_t padding;
};

/* Followed by nr_entries struct gpu_mem_entry. */
struct gpu_attach_backing {
	struct gpu_hdr hdr;
	uint32_t resource_id;
	uint32_t nr_entries;
};

struct gpu_mem_entry {
	uint64_t addr;
	uint32_t length;
	uint32_t padding;
};

/* 3D. */

struct gpu_get_capset_info {
	struct gpu_hdr hdr;
	uint32_t capset_index;
	uint32_t padding;
};

struct gpu_resp_capset_info {
	struct gpu_hdr hdr;
	uint32_t capset_id;
	uint32_t capset_max_version;
	uint32_t capset_max_size;
	uint32_t padding;
};

/* The response: the header, then the capset. */
struct gpu_get_capset {
	struct gpu_hdr hdr;
	uint32_t capset_id;
	uint32_t capset_version;
};

struct gpu_ctx_create {
	struct gpu_hdr hdr;             /* (its ctx_id the new one's) */
	uint32_t nlen;
	uint32_t context_init;
	char debug_name[64];
};

/* CTX_ATTACH_RESOURCE, CTX_DETACH_RESOURCE (hdr.ctx_id the context). */
struct gpu_ctx_resource {
	struct gpu_hdr hdr;
	uint32_t resource_id;
	uint32_t padding;
};

struct gpu_resource_create_3d {
	struct gpu_hdr hdr;
	uint32_t resource_id;
	uint32_t target;
	uint32_t format;
	uint32_t bind;
	uint32_t width, height, depth;
	uint32_t array_size;
	uint32_t last_level;
	uint32_t nr_samples;
	uint32_t flags;
	uint32_t padding;
};

struct gpu_box {
	uint32_t x, y, z, w, h, d;
};

/* TRANSFER_TO_HOST_3D, TRANSFER_FROM_HOST_3D. */
struct gpu_transfer_host_3d {
	struct gpu_hdr hdr;
	struct gpu_box box;
	uint64_t offset;
	uint32_t resource_id;
	uint32_t level;
	uint32_t stride;
	uint32_t layer_stride;
};

/* Followed by size bytes of the context's commands (virgl's). */
struct gpu_cmd_submit {
	struct gpu_hdr hdr;
	uint32_t size;
	uint32_t num_in_fences;
};

#endif
