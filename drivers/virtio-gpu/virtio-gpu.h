/*
 * The virtio GPU's commands, as far as its 2D part goes (the virtio
 * specification, section 5.7).  Little endian, as we are.
 */
#ifndef _VIRTIO_GPU_H_
#define _VIRTIO_GPU_H_

#include <stdint.h>

#define GPU_CONTROLQ            0
#define GPU_MAX_SCANOUTS        16

/* The device's configuration. */
#define GPU_CONFIG_EVENTS_READ  0x00
#define GPU_CONFIG_EVENTS_CLEAR 0x04
#define  GPU_EVENT_DISPLAY      0x1     /* the host's displays changed */
#define GPU_CONFIG_NUM_SCANOUTS 0x08

enum {
	GPU_CMD_GET_DISPLAY_INFO = 0x0100,
	GPU_CMD_RESOURCE_CREATE_2D,
	GPU_CMD_RESOURCE_UNREF,
	GPU_CMD_SET_SCANOUT,
	GPU_CMD_RESOURCE_FLUSH,
	GPU_CMD_TRANSFER_TO_HOST_2D,
	GPU_CMD_RESOURCE_ATTACH_BACKING,
	GPU_CMD_RESOURCE_DETACH_BACKING,

	GPU_RESP_OK_NODATA = 0x1100,
	GPU_RESP_OK_DISPLAY_INFO,
	GPU_RESP_ERR_UNSPEC = 0x1200,
};

#define GPU_FORMAT_B8G8R8X8_UNORM 2

struct gpu_hdr {
	uint32_t type;
	uint32_t flags;
	uint64_t fence_id;
	uint32_t ctx_id;
	uint8_t ring_idx;
	uint8_t padding[3];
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

#endif
