/*
 * libvirtio: virtio devices on PCI, for drivers (the virtio 1.2
 * specification, OASIS: "virtio-v1.2").
 *
 * Virtual machines' devices (QEMU's virtio-gpu, ...) are virtio
 * devices: a common interface for finding out what the device can do
 * (features) and for queues (virtqueues) of buffers in memory that the
 * driver gives the device and the device gives back, used.  Only the
 * "modern" PCI interface (virtio 1.0 and later: its registers found by
 * PCI capabilities) is spoken, and only split virtqueues.
 *
 *	struct virtio_dev v = { 0 };
 *	if (!virtio_find(VIRTIO_ID_GPU, &v) || virtio_init(&v, wanted) < 0) ...
 *	virtio_queue(&v, 0, 64, &q);
 *	virtio_ready(&v);
 *	virtq_add(&q, bufs, 1, 1, cookie);
 *	virtq_kick(&q);
 *	while (!(cookie = virtq_used(&q, &len)))
 *		virtio_wait(&v, deadline);
 *
 * Buffers are DMA memory (pci_dma_alloc, or a DMA memory object's pages):
 * their physical addresses are what the device is given.  One interrupt
 * (MSI-X's first vector) serves the configuration and every queue.
 * Nothing here takes a lock: a device is one thread's at a time.
 */
#ifndef _INIX_VIRTIO_H_
#define _INIX_VIRTIO_H_

#include <stdbool.h>
#include <stdint.h>
#include <inix/pci.h>

#define VIRTIO_VENDOR           0x1af4
#define VIRTIO_ID_9P            9       /* device types (PCI device 0x1040 + type) */
#define VIRTIO_ID_GPU           16

/* Features every device may offer (the device's own are below 24). */
#define VIRTIO_F_VERSION_1      (1ull << 32)    /* the modern interface: required */
#define VIRTIO_F_ACCESS_PLATFORM (1ull << 33)   /* DMA goes through the IOMMU */

/* A buffer of a request: device-readable ("out") or device-writable ("in"). */
struct virtq_buf {
	uint64_t addr;          /* physical */
	uint32_t len;
};

struct virtq_desc {
	uint64_t addr;
	uint32_t len;
	uint16_t flags;
	uint16_t next;
};

#define VIRTQ_DESC_F_NEXT  1
#define VIRTQ_DESC_F_WRITE 2

struct virtq_used_elem {
	uint32_t id;            /* head of the chain */
	uint32_t len;           /* bytes the device wrote */
};

struct virtio_dev;

struct virtq {
	struct virtio_dev *dev;
	unsigned index, size;
	struct virtq_desc *desc;
	volatile uint16_t *avail;       /* flags, idx, ring[size] */
	volatile uint16_t *used;        /* flags, idx, then struct virtq_used_elem[size] */
	volatile uint16_t *notify;
	uint16_t free;                  /* first free descriptor (a chain through next) */
	uint16_t nfree;
	uint16_t avail_idx, used_idx;   /* ours: what we have added, and taken back */
	void **cookies;                 /* by head */
};

struct virtio_dev {
	struct pci_dev pci;
	volatile uint8_t *common;       /* the common configuration */
	volatile uint8_t *notify;       /* the queues' notification area */
	uint32_t notify_mul;
	volatile uint8_t *device;       /* the device's own configuration */
	int irq;                        /* endpoint its interrupt is notified on; -1: we poll */
	uint64_t features;              /* agreed on */
};

/*
 * Take the next virtio function of the given type that no driver has,
 * into *v (zeroed first, the first time).  False if there is none (or
 * the type is not one this library knows the PCI class of).
 */
bool virtio_find(unsigned type, struct virtio_dev *v);

/*
 * Reset the device, find its registers, and agree on the features it
 * offers of 'want' (VIRTIO_F_VERSION_1 is always asked for); its
 * interrupt is routed to an endpoint of its own.  Then set up the
 * queues, and virtio_ready.  0 or -errno.
 */
int virtio_init(struct virtio_dev *v, uint64_t want);

/* Set up queue i with at most max entries (a power of two). 0 or -errno. */
int virtio_queue(struct virtio_dev *v, unsigned i, unsigned max, struct virtq *q);

/* The driver is ready: the device may start. */
void virtio_ready(struct virtio_dev *v);

/* The device failed us: tell it so (it stops). */
void virtio_fail(struct virtio_dev *v);

/*
 * Add a request: nout buffers the device reads, then nin it writes.
 * cookie (not NULL) comes back from virtq_used when it is done.
 * -EAGAIN if the queue has no room now.
 */
int virtq_add(struct virtq *q, const struct virtq_buf *bufs, unsigned nout, unsigned nin,
	      void *cookie);

/* Tell the device there are requests to look at. */
void virtq_kick(struct virtq *q);

/* A request done, its cookie (and in *len what the device wrote); NULL if none is. */
void *virtq_used(struct virtq *q, uint32_t *len);

/*
 * Wait for the device's interrupt, until 'deadline' (sys_clock time):
 * -ETIMEDOUT then.  Without one it sleeps a little and returns.
 */
int virtio_wait(struct virtio_dev *v, uint64_t deadline);

/* The device's own configuration: its fields, by offset. */
static inline uint32_t virtio_config32(const struct virtio_dev *v, unsigned off)
{
	return *(volatile uint32_t *)(v->device + off);
}

static inline void virtio_set_config32(struct virtio_dev *v, unsigned off, uint32_t val)
{
	*(volatile uint32_t *)(v->device + off) = val;
}

#endif
