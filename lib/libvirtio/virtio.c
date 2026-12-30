/*
 * libvirtio: virtio's PCI transport and split virtqueues (see
 * <inix/virtio.h>; the specification's sections 4.1 and 2.7).
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <inix/ipc.h>
#include <inix/sys.h>
#include <inix/virtio.h>

/* The vendor capability that says where a structure is (cfg_type, in a BAR). */
#define PCI_CAP_VENDOR  0x09
#define CAP_COMMON      1
#define CAP_NOTIFY      2
#define CAP_ISR         3
#define CAP_DEVICE      4

/* The common configuration's registers. */
#define DEVICE_FEATURE_SELECT 0x00
#define DEVICE_FEATURE  0x04
#define DRIVER_FEATURE_SELECT 0x08
#define DRIVER_FEATURE  0x0c
#define CONFIG_MSIX     0x10
#define NUM_QUEUES      0x12
#define STATUS          0x14
#define QUEUE_SELECT    0x16
#define QUEUE_SIZE      0x18
#define QUEUE_MSIX      0x1a
#define QUEUE_ENABLE    0x1c
#define QUEUE_NOTIFY_OFF 0x1e
#define QUEUE_DESC      0x20
#define QUEUE_DRIVER    0x28            /* the available ring */
#define QUEUE_DEVICE    0x30            /* the used ring */

#define S_ACKNOWLEDGE   0x01
#define S_DRIVER        0x02
#define S_DRIVER_OK     0x04
#define S_FEATURES_OK   0x08
#define S_FAILED        0x80

#define NO_VECTOR       0xffff
#define POLL_US         1000

static inline uint8_t rd8(struct virtio_dev *v, unsigned r) { return v->common[r]; }
static inline void wr8(struct virtio_dev *v, unsigned r, uint8_t x) { v->common[r] = x; }
static inline uint16_t rd16(struct virtio_dev *v, unsigned r)
{
	return *(volatile uint16_t *)(v->common + r);
}
static inline void wr16(struct virtio_dev *v, unsigned r, uint16_t x)
{
	*(volatile uint16_t *)(v->common + r) = x;
}
static inline uint32_t rd32(struct virtio_dev *v, unsigned r)
{
	return *(volatile uint32_t *)(v->common + r);
}
static inline void wr32(struct virtio_dev *v, unsigned r, uint32_t x)
{
	*(volatile uint32_t *)(v->common + r) = x;
}
/* (As two halves, low first, as the specification allows.) */
static inline void wr64(struct virtio_dev *v, unsigned r, uint64_t x)
{
	wr32(v, r, (uint32_t)x);
	wr32(v, r + 4, x >> 32);
}

/*
 * Each type's PCI class.  Only functions of it are looked at (and so
 * taken for a moment): never another driver's devices, which it may be
 * looking for at the same time.
 */
static int class_of(unsigned type)
{
	switch (type) {
	case VIRTIO_ID_GPU:
		return 0x03;            /* display */
	case VIRTIO_ID_9P:
		return 0x00;            /* (QEMU's: 0x0002, "unclassified") */
	default:
		return -1;
	}
}

bool virtio_find(unsigned type, struct virtio_dev *v)
{
	int class = class_of(type);
	while (class >= 0 && pci_find_class(class, -1, -1, &v->pci)) {
		/*
		 * A modern device's ID says its type; a transitional one's
		 * (0x1000 to 0x103f, legacy and modern both: QEMU's
		 * virtio-9p-pci) is its subsystem's.
		 */
		uint16_t d = v->pci.device;
		if (v->pci.vendor == VIRTIO_VENDOR &&
		    (d == 0x1040 + type ||
		     (d >= 0x1000 && d <= 0x103f && pci_read16(&v->pci, 0x2e) == type)))
			return true;
		pci_release(&v->pci);
	}
	return false;
}

/*
 * Find the structures the vendor capabilities point at, mapping each
 * BAR once (they usually share one).
 */
static int find_regs(struct virtio_dev *v)
{
	volatile uint8_t *bars[6] = { 0 };
	uint64_t sizes[6];

	if (!(pci_read16(&v->pci, PCI_STATUS) & PCI_STATUS_CAPS))
		return -ENODEV;
	for (unsigned at = pci_read8(&v->pci, PCI_CAP_PTR) & ~3u, n = 0; at && n < 48;
	     at = pci_read8(&v->pci, at + 1) & ~3u, n++) {
		if (pci_read8(&v->pci, at) != PCI_CAP_VENDOR)
			continue;
		unsigned type = pci_read8(&v->pci, at + 3), bar = pci_read8(&v->pci, at + 4);
		uint32_t off = pci_read32(&v->pci, at + 8), len = pci_read32(&v->pci, at + 12);
		if (type < CAP_COMMON || type > CAP_DEVICE || type == CAP_ISR || bar > 5)
			continue;
		if (!bars[bar] && !(bars[bar] = pci_map_bar(&v->pci, bar, MAP_UNCACHED,
							   &sizes[bar])))
			continue;
		if ((uint64_t)off + len > sizes[bar])
			continue;
		volatile uint8_t *p = bars[bar] + off;
		if (type == CAP_COMMON && !v->common)
			v->common = p;
		else if (type == CAP_NOTIFY && !v->notify) {
			v->notify = p;
			v->notify_mul = pci_read32(&v->pci, at + 16);
		} else if (type == CAP_DEVICE && !v->device)
			v->device = p;
	}
	return v->common && v->notify ? 0 : -ENODEV;
}

int virtio_init(struct virtio_dev *v, uint64_t want)
{
	int err = find_regs(v);
	if (err)
		return err;
	pci_write16(&v->pci, PCI_COMMAND,
		    pci_read16(&v->pci, PCI_COMMAND) | PCI_CMD_MEMORY | PCI_CMD_MASTER);

	/* Reset (wait for it to read back 0), and say we have seen it and can drive it. */
	wr8(v, STATUS, 0);
	for (int i = 0; i < 1000 && rd8(v, STATUS); i++)
		usleep(1000);
	wr8(v, STATUS, S_ACKNOWLEDGE);
	wr8(v, STATUS, S_ACKNOWLEDGE | S_DRIVER);

	want |= VIRTIO_F_VERSION_1 | VIRTIO_F_ACCESS_PLATFORM;
	uint64_t offered = 0;
	for (unsigned half = 0; half < 2; half++) {
		wr32(v, DEVICE_FEATURE_SELECT, half);
		offered |= (uint64_t)rd32(v, DEVICE_FEATURE) << (32 * half);
	}
	v->features = offered & want;
	if (!(v->features & VIRTIO_F_VERSION_1))
		return -ENODEV;                 /* (a legacy device) */
	for (unsigned half = 0; half < 2; half++) {
		wr32(v, DRIVER_FEATURE_SELECT, half);
		wr32(v, DRIVER_FEATURE, v->features >> (32 * half));
	}
	wr8(v, STATUS, S_ACKNOWLEDGE | S_DRIVER | S_FEATURES_OK);
	if (!(rd8(v, STATUS) & S_FEATURES_OK)) {
		virtio_fail(v);
		return -ENODEV;
	}

	/* One interrupt for everything; without it, we poll. */
	v->irq = sys_endpoint_create();
	if (v->irq >= 0 && pci_enable_msi(&v->pci, v->irq, 1) == 0) {
		wr16(v, CONFIG_MSIX, 0);
		if (rd16(v, CONFIG_MSIX) == NO_VECTOR) {
			sys_handle_close(v->irq);
			v->irq = -1;
		}
	} else {
		if (v->irq >= 0)
			sys_handle_close(v->irq);
		v->irq = -1;
	}
	return 0;
}

int virtio_queue(struct virtio_dev *v, unsigned i, unsigned max, struct virtq *q)
{
	if (i >= rd16(v, NUM_QUEUES))
		return -ENOENT;
	wr16(v, QUEUE_SELECT, i);
	unsigned size = rd16(v, QUEUE_SIZE);
	if (size == 0)
		return -ENOENT;
	while (size > max)
		size /= 2;              /* (queue sizes are powers of two) */

	/* The descriptors (16 bytes each), the available ring, then the used ring, 4 aligned. */
	size_t desc_len = 16 * size, avail_len = 6 + 2 * size, used_len = 6 + 8 * size;
	size_t used_at = (desc_len + avail_len + 3) & ~3ul;
	uint64_t pa;
	uint8_t *mem = pci_dma_alloc(&v->pci, used_at + used_len, &pa);
	void **cookies = calloc(size, sizeof(void *));
	if (!mem || !cookies) {
		free(cookies);
		return -ENOMEM;
	}
	*q = (struct virtq){
		.dev = v, .index = i, .size = size,
		.desc = (struct virtq_desc *)mem,
		.avail = (volatile uint16_t *)(mem + desc_len),
		.used = (volatile uint16_t *)(mem + used_at),
		.free = 0, .nfree = size, .cookies = cookies,
	};
	for (unsigned d = 0; d < size; d++)
		q->desc[d].next = d + 1;
	q->notify = (volatile uint16_t *)(v->notify + rd16(v, QUEUE_NOTIFY_OFF) * v->notify_mul);

	wr16(v, QUEUE_SIZE, size);
	wr64(v, QUEUE_DESC, pa);
	wr64(v, QUEUE_DRIVER, pa + desc_len);
	wr64(v, QUEUE_DEVICE, pa + used_at);
	if (v->irq >= 0) {
		wr16(v, QUEUE_MSIX, 0);
		if (rd16(v, QUEUE_MSIX) == NO_VECTOR)
			return -EIO;
	}
	wr16(v, QUEUE_ENABLE, 1);
	return 0;
}

void virtio_ready(struct virtio_dev *v)
{
	wr8(v, STATUS, S_ACKNOWLEDGE | S_DRIVER | S_FEATURES_OK | S_DRIVER_OK);
}

void virtio_fail(struct virtio_dev *v)
{
	wr8(v, STATUS, rd8(v, STATUS) | S_FAILED);
}

int virtq_add(struct virtq *q, const struct virtq_buf *bufs, unsigned nout, unsigned nin,
	      void *cookie)
{
	unsigned n = nout + nin;
	if (n == 0 || !cookie)
		return -EINVAL;
	if (n > q->nfree)
		return -EAGAIN;
	uint16_t head = q->free, d = head, last = head;
	for (unsigned i = 0; i < n; i++) {
		struct virtq_desc *e = &q->desc[d];
		e->addr = bufs[i].addr;
		e->len = bufs[i].len;
		e->flags = (i >= nout ? VIRTQ_DESC_F_WRITE : 0) | (i + 1 < n ? VIRTQ_DESC_F_NEXT : 0);
		last = d;
		d = e->next;
	}
	q->free = q->desc[last].next;
	q->nfree -= n;
	q->cookies[head] = cookie;

	/* The descriptors are written before the device can see the ring entry. */
	q->avail[2 + q->avail_idx % q->size] = head;
	__atomic_thread_fence(__ATOMIC_RELEASE);
	q->avail[1] = ++q->avail_idx;
	return 0;
}

void virtq_kick(struct virtq *q)
{
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	*q->notify = q->index;
}

void *virtq_used(struct virtq *q, uint32_t *len)
{
	if (q->used[1] == q->used_idx)
		return NULL;
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
	volatile struct virtq_used_elem *u =
		(volatile struct virtq_used_elem *)(q->used + 2) + q->used_idx % q->size;
	uint16_t head = u->id, d = head;
	if (len)
		*len = u->len;
	q->used_idx++;

	/* The chain goes back on the free list. */
	unsigned n = 1;
	while (q->desc[d].flags & VIRTQ_DESC_F_NEXT) {
		d = q->desc[d].next;
		n++;
	}
	q->desc[d].next = q->free;
	q->free = head;
	q->nfree += n;
	void *cookie = q->cookies[head];
	q->cookies[head] = NULL;
	return cookie;
}

int virtio_wait(struct virtio_dev *v, uint64_t deadline)
{
	if (v->irq < 0) {
		if (sys_clock() >= deadline)
			return -ETIMEDOUT;
		usleep(POLL_US);
		return 0;
	}
	struct ipc_msg m = { 0 };
	long r = ipc_recv_until(v->irq, deadline, &m);
	return r == -ETIMEDOUT ? -ETIMEDOUT : 0;
}
