/*
 * xhci: the USB host controller (xHCI).
 *
 * The controller is taken from the firmware (its legacy support's
 * semaphore), reset, and given a device context array, scratchpad
 * pages if it wants them, a command ring, and one event ring on
 * interrupter 0, whose interrupt (MSI) is a notification on the
 * driver's interrupt endpoint (usb.c's event thread then calls
 * xhci_events).  Without MSI, that thread polls.
 *
 * Rings are a page of TRBs each, the last a link back to the first.
 * Each endpoint has at most one transfer (TD) on its ring at a time,
 * and the controller one command: so an event is matched to what it
 * ends by its endpoint (or the command ring) alone, and a ring never
 * fills.  A transfer that fails or takes too long leaves its endpoint
 * halted or is stopped; the ring then goes on after it (Reset or Stop
 * Endpoint, and Set TR Dequeue Pointer).
 *
 * Each slot's memory (contexts, endpoint rings, a page for control
 * transfers) is kept for the next device given that slot: pci_dma_alloc
 * memory is never freed, and devices come and go.
 *
 * Everything here is called with usb_lock held; waits let it go.
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <inix/pci.h>
#include <inix/sys.h>
#include "usb.h"
#include "xhci.h"

#define PAGE            4096
#define RING_TRBS       (PAGE / sizeof(struct trb))     /* the last is the link */
#define EVENT_TRBS      (PAGE / sizeof(struct trb))
#define MAX_SLOTS       64
#define CMD_TIMEOUT     5000000000ull                   /* 5 s */
#define CONTROL_TIMEOUT 5000000000ull

struct ring {
	struct trb *trb;
	uint64_t phys;
	unsigned enq;                   /* the next TRB to fill */
	uint32_t cycle;                 /* the producer's cycle bit */
	uint32_t len[RING_TRBS];        /* bytes in each TRB, for short packets */
};

struct usb_xfer {
	bool done;
	int code;                       /* the completion code that ended it */
	bool short_seen;
	uint32_t length, actual;
	unsigned first, last;           /* its TRBs on the ring */
	bool control;
	usb_intr_fn fn;                 /* (interrupt transfers) */
	void *ctx;
	struct usb_dev *dev;
};

struct pipe {
	struct ring ring;
	unsigned mps;
	struct usb_xfer *busy;          /* the transfer on the ring, if any */
	struct usb_xfer xfer;
	bool in_use;                    /* someone is waiting for its transfer */
	bool halted;
};

struct slot {
	struct usb_dev *dev;
	uint8_t *out, *in;              /* device and input contexts */
	uint64_t out_phys, in_phys;
	struct pipe *pipe[32];          /* by DCI (1: endpoint 0) */
	uint8_t *buf;
	uint64_t buf_phys;
};

struct xhci {
	struct pci_dev pci;
	int index;
	volatile uint8_t *cap, *op, *rt;
	volatile uint32_t *db;
	uint16_t version;
	unsigned nslots, nports, ctx_size;
	uint64_t *dcbaa;
	uint64_t dcbaa_phys;
	struct ring cmd;
	bool cmd_busy, cmd_done;
	unsigned cmd_index;
	int cmd_code, cmd_slot;
	volatile struct trb *ev;
	uint64_t ev_phys;
	unsigned ev_deq;
	uint32_t ev_cycle;
	struct slot slots[MAX_SLOTS + 1];
};

static inline uint32_t rd(volatile uint8_t *base, unsigned reg)
{
	return *(volatile uint32_t *)(base + reg);
}

static inline void wr(volatile uint8_t *base, unsigned reg, uint32_t v)
{
	*(volatile uint32_t *)(base + reg) = v;
}

/* 64-bit registers, low half first. */
static void wr64(volatile uint8_t *base, unsigned reg, uint64_t v)
{
	wr(base, reg, (uint32_t)v);
	wr(base, reg + 4, v >> 32);
}

/* Wait (up to ms) until (reg & mask) == want; false if it never is. */
static bool wait_reg(volatile uint8_t *base, unsigned reg, uint32_t mask, uint32_t want,
		     unsigned ms)
{
	uint64_t end = sys_clock() + ms * 1000000ull;
	while ((rd(base, reg) & mask) != want) {
		if (sys_clock() > end)
			return false;
		usb_sleep(1);
	}
	return true;
}

void *xhci_dma(struct xhci *hc, size_t size, uint64_t *phys)
{
	return pci_dma_alloc(&hc->pci, size, phys);
}

unsigned xhci_ports(struct xhci *hc)
{
	return hc->nports;
}

int xhci_index(struct xhci *hc)
{
	return hc->index;
}

/* ------------------------------------------------------------- rings */

/* Empty the ring: every TRB the controller's to wait at, and the link. */
static void ring_reset(struct ring *r)
{
	memset(r->trb, 0, PAGE);
	r->enq = 0;
	r->cycle = 1;
	struct trb *link = &r->trb[RING_TRBS - 1];
	link->param = r->phys;
	link->control = TRB_TYPE(T_LINK) | TRB_TC;      /* (not the controller's yet) */
}

static bool ring_init(struct xhci *hc, struct ring *r)
{
	if (!(r->trb = xhci_dma(hc, PAGE, &r->phys)))
		return false;
	ring_reset(r);
	return true;
}

/*
 * Put TRBs t[0..n) (with their lengths, or NULL) on the ring as one
 * transfer, or a command, and store where it is.  The first TRB is
 * handed over last, so that the controller sees all or none of it.
 */
static void ring_put(struct ring *r, const struct trb *t, const uint32_t *lens, int n,
		     unsigned *first, unsigned *last)
{
	unsigned start = r->enq;

	for (int i = 0; i < n; i++) {
		struct trb *d = &r->trb[r->enq];
		uint32_t cycle = i == 0 ? r->cycle ^ 1 : r->cycle;
		d->param = t[i].param;
		d->status = t[i].status;
		__atomic_thread_fence(__ATOMIC_RELEASE);
		d->control = (t[i].control & ~TRB_CYCLE) | cycle;
		r->len[r->enq] = lens ? lens[i] : 0;
		*last = r->enq;
		if (++r->enq == RING_TRBS - 1) {
			/* The link, chained if the transfer goes on past it. */
			struct trb *link = &r->trb[RING_TRBS - 1];
			__atomic_thread_fence(__ATOMIC_RELEASE);
			link->control = TRB_TYPE(T_LINK) | TRB_TC |
					(t[i].control & TRB_CHAIN) | r->cycle;
			r->enq = 0;
			r->cycle ^= 1;
		}
	}
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	r->trb[start].control ^= TRB_CYCLE;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);        /* (before the doorbell) */
	*first = start;
}

/* Is TRB i in [first, last], on a ring that may have wrapped between them? */
static bool in_td(unsigned i, unsigned first, unsigned last)
{
	return first <= last ? i >= first && i <= last : i >= first || i <= last;
}

/* A TRB's index on ring r from its address, or -1. */
static int ring_index(const struct ring *r, uint64_t pa)
{
	if (pa < r->phys || pa >= r->phys + PAGE || (pa & 15))
		return -1;
	return (pa - r->phys) / sizeof(struct trb);
}

/* ---------------------------------------------------------- commands */

/*
 * Run a command, one at a time; its completion code (or -ETIMEDOUT).
 * The slot it names, for Enable Slot, goes in *slot.
 */
static int command(struct xhci *hc, uint64_t param, uint32_t control, int *slot)
{
	while (hc->cmd_busy)
		usb_wait(UINT64_MAX);
	hc->cmd_busy = true;
	hc->cmd_done = false;
	struct trb t = { .param = param, .control = control };
	unsigned first;
	ring_put(&hc->cmd, &t, NULL, 1, &first, &hc->cmd_index);
	hc->db[0] = 0;

	uint64_t end = sys_clock() + CMD_TIMEOUT;
	while (!hc->cmd_done && usb_wait(end))
		;
	int code = hc->cmd_done ? hc->cmd_code : -ETIMEDOUT;
	if (slot)
		*slot = hc->cmd_slot;
	hc->cmd_busy = false;
	pthread_cond_broadcast(&usb_cond);
	if (code == -ETIMEDOUT)
		syslog(LOG_WARNING, "usb%d: a command (type %u) timed out", hc->index,
		       TRB_GET_TYPE(control));
	return code;
}

/* ------------------------------------------------------------ events */

static void xfer_finish(struct pipe *p, struct usb_xfer *x, int code)
{
	x->done = true;
	x->code = code;
	p->busy = NULL;
	if (code != CC_SUCCESS && code != CC_SHORT)
		p->halted = code == CC_STALL || code == CC_TRANSACTION || code == 3 /* babble */;
	if (x->fn) {
		usb_intr_fn fn = x->fn;
		int r = code == CC_SUCCESS || code == CC_SHORT ? (int)x->actual : -EIO;
		fn(x->dev, x->ctx, r);
	}
	pthread_cond_broadcast(&usb_cond);
}

static void transfer_event(struct xhci *hc, uint64_t param, uint32_t status, uint32_t control)
{
	unsigned s = TRB_GET_SLOT(control), dci = TRB_GET_EP(control);
	if (s == 0 || s > hc->nslots || dci == 0 || !hc->slots[s].pipe[dci])
		return;
	struct pipe *p = hc->slots[s].pipe[dci];
	struct usb_xfer *x = p->busy;
	int i = ring_index(&p->ring, param);
	if (!x || i < 0 || !in_td(i, x->first, x->last))
		return;                         /* (one given up on) */

	int code = TRB_CODE(status);
	if (code == CC_SHORT) {
		/* The bytes before this TRB, and what of it was moved. */
		uint32_t n = 0;
		for (unsigned j = x->first; j != (unsigned)i; j = (j + 1) % (RING_TRBS - 1))
			n += p->ring.len[j];
		uint32_t residue = TRB_RESIDUE(status);
		x->actual = n + (p->ring.len[i] > residue ? p->ring.len[i] - residue : 0);
		if (x->control)
			x->actual -= 8;         /* (the setup stage's own) */
		x->short_seen = true;
		if (x->control && (unsigned)i != x->last)
			return;                 /* the status stage ends it */
		xfer_finish(p, x, CC_SHORT);
		return;
	}
	if (code == CC_SUCCESS && (unsigned)i != x->last)
		return;                         /* (not an end we asked for) */
	if (code == CC_SUCCESS && !x->short_seen)
		x->actual = x->length - (x->control ? 0 : TRB_RESIDUE(status));
	xfer_finish(p, x, code);
}

void xhci_events(struct xhci *hc)
{
	bool any = false;

	for (;;) {
		volatile struct trb *e = &hc->ev[hc->ev_deq];
		uint32_t control = e->control;
		if ((control & TRB_CYCLE) != hc->ev_cycle)
			break;
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		uint64_t param = e->param;
		uint32_t status = e->status;
		switch (TRB_GET_TYPE(control)) {
		case T_TRANSFER_EV:
			transfer_event(hc, param, status, control);
			break;
		case T_COMMAND_EV:
			if (ring_index(&hc->cmd, param) == (int)hc->cmd_index && hc->cmd_busy) {
				hc->cmd_code = TRB_CODE(status);
				hc->cmd_slot = TRB_GET_SLOT(control);
				hc->cmd_done = true;
				pthread_cond_broadcast(&usb_cond);
			}
			break;
		case T_PORT_EV:
			usb_explore_soon();
			break;
		}
		if (++hc->ev_deq == EVENT_TRBS) {
			hc->ev_deq = 0;
			hc->ev_cycle ^= 1;
		}
		any = true;
	}
	if (any)
		wr64(hc->rt, RT_ERDP, (hc->ev_phys + hc->ev_deq * sizeof(struct trb)) | ERDP_EHB);
	wr(hc->rt, RT_IMAN, IMAN_IE | IMAN_IP);
	wr(hc->op, OP_USBSTS, STS_EINT | STS_PCD);
	if (rd(hc->op, OP_USBSTS) & STS_HSE) {
		static bool said;
		if (!said)
			syslog(LOG_ERR, "usb%d: host system error", hc->index);
		said = true;
	}
}

/* ------------------------------------------------------------- ports */

static uint32_t portsc(struct xhci *hc, int port)
{
	return rd(hc->op, OP_PORTSC(port));
}

bool xhci_port_connected(struct xhci *hc, int port)
{
	return portsc(hc, port) & PORT_CCS;
}

/* Did the port's connection change (since last asked)?  Clears its changes. */
bool xhci_port_changed(struct xhci *hc, int port)
{
	uint32_t v = portsc(hc, port);
	if (v & PORT_CHANGES)
		wr(hc->op, OP_PORTSC(port), (v & PORT_KEEP) | (v & PORT_CHANGES));
	return v & PORT_CSC;
}

/*
 * Reset the port, unless it is enabled already (a SuperSpeed port is,
 * once its link is up); the device's speed, or -errno.
 */
int xhci_port_reset(struct xhci *hc, int port)
{
	uint32_t v = portsc(hc, port);
	if (!(v & PORT_CCS))
		return -ENODEV;
	if (!(v & PORT_PED)) {
		wr(hc->op, OP_PORTSC(port), (v & PORT_KEEP) | PORT_PR);
		if (!wait_reg(hc->op, OP_PORTSC(port), PORT_PRC, PORT_PRC, 500))
			return -ETIMEDOUT;
		usb_sleep(10);                  /* (reset recovery) */
		v = portsc(hc, port);
		wr(hc->op, OP_PORTSC(port), (v & PORT_KEEP) | PORT_PRC);
		if (!(v & PORT_PED))
			return -EIO;
	}
	return PORT_SPEED(v);
}

/* ---------------------------------------------------------- contexts */

static uint32_t *ctx(struct xhci *hc, uint8_t *base, unsigned i)
{
	return (uint32_t *)(base + i * hc->ctx_size);
}

/* The input context's control, slot and endpoint (by DCI) contexts. */
#define IN_CONTROL(hc, s)   ctx(hc, (s)->in, 0)
#define IN_SLOT(hc, s)      ctx(hc, (s)->in, 1)
#define IN_EP(hc, s, dci)   ctx(hc, (s)->in, 1 + (dci))
#define OUT_SLOT(hc, s)     ctx(hc, (s)->out, 0)
#define OUT_EP(hc, s, dci)  ctx(hc, (s)->out, dci)

static struct pipe *pipe_get(struct xhci *hc, struct slot *s, unsigned dci)
{
	if (!s->pipe[dci]) {
		struct pipe *p = calloc(1, sizeof(*p));
		if (!p || !ring_init(hc, &p->ring)) {
			free(p);
			return NULL;
		}
		s->pipe[dci] = p;
	}
	struct pipe *p = s->pipe[dci];
	ring_reset(&p->ring);
	p->busy = NULL;
	p->in_use = p->halted = false;
	return p;
}

static void ep_dequeue(uint32_t *ep, struct ring *r)
{
	uint64_t dq = r->phys | r->cycle;
	ep[2] = (uint32_t)dq;
	ep[3] = dq >> 32;
}

/* ----------------------------------------------------------- devices */

static unsigned dci_of(uint8_t ep)
{
	return ep == 0 ? 1 : 2 * EP_NUM(ep) + !!(ep & EP_IN);
}

/* Give up on a pipe's transfer, and have its ring go on after it. */
static void pipe_recover(struct usb_dev *dev, unsigned dci)
{
	struct xhci *hc = dev->hc;
	struct pipe *p = hc->slots[dev->slot].pipe[dci];
	uint32_t sel = TRB_SLOT(dev->slot) | TRB_EP(dci);
	if (p->busy)
		p->busy->done = true;
	p->busy = NULL;
	if (dev->gone)
		return;
	uint32_t state = EP_STATE(OUT_EP(hc, &hc->slots[dev->slot], dci)[0]);
	if (p->halted || state == EPS_HALTED)
		command(hc, 0, TRB_TYPE(T_RESET_EP) | sel, NULL);
	else
		command(hc, 0, TRB_TYPE(T_STOP_EP) | sel, NULL);
	p->halted = false;
	command(hc, (p->ring.phys + p->ring.enq * sizeof(struct trb)) | p->ring.cycle,
		TRB_TYPE(T_SET_DEQUEUE) | sel, NULL);
}

/*
 * Put a transfer of TRBs t[0..n) on endpoint dci and, unless it is an
 * interrupt transfer (fn), wait for it: the bytes moved, or -errno.
 */
static int submit(struct usb_dev *dev, unsigned dci, const struct trb *t, const uint32_t *lens,
		  int n, uint32_t length, bool control, uint64_t timeout, usb_intr_fn fn,
		  void *ctx)
{
	struct xhci *hc = dev->hc;
	struct pipe *p = hc->slots[dev->slot].pipe[dci];
	if (!p)
		return -EINVAL;
	while (!dev->gone && (p->in_use || p->busy))
		usb_wait(UINT64_MAX);
	if (dev->gone)
		return -ENODEV;

	struct usb_xfer *x = &p->xfer;
	*x = (struct usb_xfer){ .length = length, .control = control, .fn = fn, .ctx = ctx,
				.dev = dev };
	ring_put(&p->ring, t, lens, n, &x->first, &x->last);
	p->busy = x;
	hc->db[dev->slot] = dci;
	if (fn)
		return 0;

	p->in_use = true;
	uint64_t end = sys_clock() + timeout;
	while (!x->done && !dev->gone && usb_wait(end))
		;
	int r;
	if (dev->gone)
		r = -ENODEV;
	else if (!x->done)
		r = -ETIMEDOUT;
	else if (x->code == CC_SUCCESS || x->code == CC_SHORT)
		r = x->actual;
	else
		r = x->code == CC_STALL ? -EPIPE : -EIO;
	if (r < 0 && r != -ENODEV)
		pipe_recover(dev, dci);
	p->in_use = false;
	pthread_cond_broadcast(&usb_cond);
	return r;
}

int usb_control(struct usb_dev *dev, uint8_t type, uint8_t req, uint16_t value,
		uint16_t index, void *data, uint16_t len)
{
	if (len > PAGE)
		return -EINVAL;
	bool in = type & RT_IN;
	struct trb t[3];
	uint32_t lens[3] = { 8, len, 0 };
	int n = 0;
	t[n++] = (struct trb){
		.param = type | (uint32_t)req << 8 | (uint32_t)value << 16 |
			 (uint64_t)index << 32 | (uint64_t)len << 48,
		.status = 8,
		.control = TRB_TYPE(T_SETUP) | TRB_IDT |
			   (len == 0 ? 0 : in ? TRB_TRT_IN : TRB_TRT_OUT),
	};
	if (len) {
		if (!in)
			memcpy(dev->buf, data, len);
		t[n++] = (struct trb){ .param = dev->buf_phys, .status = TRB_LEN(len),
				       .control = TRB_TYPE(T_DATA) | (in ? TRB_DIR_IN | TRB_ISP : 0) };
	} else {
		lens[1] = 0;
	}
	t[n++] = (struct trb){
		.control = TRB_TYPE(T_STATUS) | TRB_IOC | (len == 0 || !in ? TRB_DIR_IN : 0),
	};
	int r = submit(dev, 1, t, lens, n, len, true, CONTROL_TIMEOUT, NULL, NULL);
	if (r > 0 && in)
		memcpy(data, dev->buf, r);
	return r;
}

/* Normal TRBs for len bytes at phys, none across a 64 KiB boundary. */
static int normal_trbs(struct trb *t, uint32_t *lens, int max, uint64_t phys, uint32_t len,
		       unsigned mps, bool in)
{
	int n = 0;
	uint32_t done = 0;
	do {
		uint32_t chunk = 0x10000 - (phys & 0xffff);
		if (chunk > len - done)
			chunk = len - done;
		if (n == max)
			return -EINVAL;
		uint32_t left = len - done - chunk;
		t[n] = (struct trb){
			.param = phys, .status = TRB_LEN(chunk) | TRB_TD_SIZE((left + mps - 1) / mps),
			.control = TRB_TYPE(T_NORMAL) | (in ? TRB_ISP : 0) |
				   (left ? TRB_CHAIN : TRB_IOC),
		};
		lens[n++] = chunk;
		phys += chunk;
		done += chunk;
	} while (done < len);
	return n;
}

int usb_bulk(struct usb_dev *dev, uint8_t ep, uint64_t phys, uint32_t len, uint64_t timeout)
{
	struct trb t[8];
	uint32_t lens[8];
	struct pipe *p = dev->hc->slots[dev->slot].pipe[dci_of(ep)];
	if (!p)
		return -EINVAL;
	int n = normal_trbs(t, lens, 8, phys, len, p->mps, ep & EP_IN);
	if (n < 0)
		return n;
	return submit(dev, dci_of(ep), t, lens, n, len, false, timeout, NULL, NULL);
}

int usb_intr(struct usb_dev *dev, uint8_t ep, uint64_t phys, uint32_t len, usb_intr_fn fn,
	     void *ctx)
{
	struct trb t = { .param = phys, .status = TRB_LEN(len),
			 .control = TRB_TYPE(T_NORMAL) | TRB_ISP | TRB_IOC };
	return submit(dev, dci_of(ep), &t, &len, 1, len, false, 0, fn, ctx);
}

/* The device's endpoint is halted (it stalled): our side, then its. */
int usb_clear_halt(struct usb_dev *dev, uint8_t ep)
{
	struct pipe *p = dev->hc->slots[dev->slot].pipe[dci_of(ep)];
	if (p && p->halted)
		pipe_recover(dev, dci_of(ep));
	return usb_control(dev, RT_ENDPOINT, REQ_CLEAR_FEATURE, FEATURE_ENDPOINT_HALT, ep,
			   NULL, 0);
}

/* A slot's memory, made the first time it is used. */
static bool slot_mem(struct xhci *hc, struct slot *s)
{
	if (!s->out) {
		s->out = xhci_dma(hc, PAGE, &s->out_phys);
		s->in = xhci_dma(hc, PAGE, &s->in_phys);
		s->buf = xhci_dma(hc, PAGE, &s->buf_phys);
		if (!s->out || !s->in || !s->buf) {
			s->out = NULL;
			return false;
		}
	}
	memset(s->out, 0, PAGE);
	memset(s->in, 0, PAGE);
	return true;
}

/* Endpoint 0's packet size, in the input context (Evaluate Context). */
static int set_mps0(struct usb_dev *dev, unsigned mps)
{
	struct xhci *hc = dev->hc;
	struct slot *s = &hc->slots[dev->slot];
	memset(s->in, 0, PAGE);
	IN_CONTROL(hc, s)[ICC_ADD] = 1u << 1;
	memcpy(IN_EP(hc, s, 1), OUT_EP(hc, s, 1), hc->ctx_size);
	IN_EP(hc, s, 1)[1] = (IN_EP(hc, s, 1)[1] & 0xffff) | EP_MPS(mps);
	if (command(hc, s->in_phys, TRB_TYPE(T_EVALUATE) | TRB_SLOT(dev->slot), NULL) != CC_SUCCESS)
		return -EIO;
	dev->mps0 = mps;
	return 0;
}

/*
 * A new device, on a port of its hub (or a root port), its port reset:
 * a slot for it, an address, and its device descriptor.
 */
struct usb_dev *xhci_address(struct xhci *hc, struct usb_dev *parent, int port, int speed)
{
	int slot;
	if (command(hc, 0, TRB_TYPE(T_ENABLE_SLOT), &slot) != CC_SUCCESS ||
	    slot <= 0 || slot > (int)hc->nslots) {
		syslog(LOG_WARNING, "usb%d: no slot for a device", hc->index);
		return NULL;
	}
	struct slot *s = &hc->slots[slot];
	struct usb_dev *dev = calloc(1, sizeof(*dev));
	struct pipe *p;
	if (!dev || !slot_mem(hc, s) || !(p = pipe_get(hc, s, 1)))
		goto fail;
	dev->hc = hc;
	dev->slot = slot;
	dev->speed = speed;
	dev->parent = parent;
	dev->port = port;
	dev->buf = s->buf;
	dev->buf_phys = s->buf_phys;
	if (parent) {
		dev->root_port = parent->root_port;
		dev->depth = parent->depth + 1;
		dev->route = parent->route | (uint32_t)(port > 15 ? 15 : port)
						 << (4 * (dev->depth - 1));
		if (speed == USB_SPEED_LOW || speed == USB_SPEED_FULL) {
			if (parent->speed == USB_SPEED_HIGH)
				dev->tt_slot = parent->slot, dev->tt_port = port;
			else
				dev->tt_slot = parent->tt_slot, dev->tt_port = parent->tt_port;
		}
	} else {
		dev->root_port = port;
	}
	dev->mps0 = speed == USB_SPEED_LOW ? 8 : speed >= USB_SPEED_SUPER ? 512 : 64;
	p->mps = dev->mps0;
	s->dev = dev;

	IN_CONTROL(hc, s)[ICC_ADD] = 1u << 0 | 1u << 1;
	uint32_t *sc = IN_SLOT(hc, s);
	sc[0] = SLOT_ROUTE(dev->route) | SLOT_SPEED(speed) | SLOT_ENTRIES(1);
	sc[1] = SLOT_ROOT_PORT(dev->root_port);
	if (dev->tt_slot)
		sc[2] = SLOT_TT_SLOT(dev->tt_slot) | SLOT_TT_PORT(dev->tt_port);
	uint32_t *ep0 = IN_EP(hc, s, 1);
	ep0[1] = EP_CERR(3) | EP_TYPE(EPT_CONTROL) | EP_MPS(dev->mps0);
	ep_dequeue(ep0, &p->ring);
	ep0[4] = EP_AVG_TRB(8);
	hc->dcbaa[slot] = s->out_phys;
	if (command(hc, s->in_phys, TRB_TYPE(T_ADDRESS) | TRB_SLOT(slot), NULL) != CC_SUCCESS) {
		syslog(LOG_WARNING, "usb%d: a device on port %d does not take an address", hc->index, port);
		goto fail;
	}

	/* Endpoint 0's real packet size (a power of two, at SuperSpeed). */
	uint8_t d8[8];
	if (usb_control(dev, RT_IN, REQ_GET_DESCRIPTOR, DESC_DEVICE << 8, 0, d8, 8) < 8)
		goto fail;
	unsigned mps = speed >= USB_SPEED_SUPER ? 1u << (d8[7] & 15) : d8[7];
	if (mps != dev->mps0 && mps >= 8 && set_mps0(dev, mps) < 0)
		goto fail;
	p->mps = dev->mps0;
	if (usb_control(dev, RT_IN, REQ_GET_DESCRIPTOR, DESC_DEVICE << 8, 0, &dev->desc,
			sizeof(dev->desc)) < (int)sizeof(dev->desc))
		goto fail;
	return dev;
fail:
	if (dev)
		dev->gone = true;
	s->dev = NULL;
	hc->dcbaa[slot] = 0;
	command(hc, 0, TRB_TYPE(T_DISABLE_SLOT) | TRB_SLOT(slot), NULL);
	free(dev);
	return NULL;
}

/* The endpoint context's Interval: 2^Interval units of 125 us. */
static unsigned ep_interval(const struct usb_dev *dev, const struct usb_endpoint_desc *e)
{
	unsigned type = EP_XFER(e->bmAttributes), b = e->bInterval;
	if (type == EP_BULK || type == EP_CONTROL)
		return 0;
	if (dev->speed >= USB_SPEED_HIGH)
		return b ? (b > 16 ? 15 : b - 1) : 0;
	if (type == EP_ISOCH)
		return (b ? b - 1 : 0) + 3;
	/* Low and full speed interrupt: bInterval frames (of 8 units). */
	unsigned i = 3;
	while (i < 10 && (2u << i) <= b * 8u)
		i++;
	return i;
}

/*
 * Configure endpoints (an interface's), and make the slot a hub's if
 * hub is given: Configure Endpoint, or Evaluate Context for a hub's
 * fields alone on controllers newer than 0.95.
 */
int xhci_configure(struct usb_dev *dev, const struct usb_ep_info *eps, int n,
		   const struct usb_hub_info *hub)
{
	struct xhci *hc = dev->hc;
	struct slot *s = &hc->slots[dev->slot];
	memset(s->in, 0, PAGE);
	uint32_t *icc = IN_CONTROL(hc, s);
	uint32_t *sc = IN_SLOT(hc, s);
	memcpy(sc, OUT_SLOT(hc, s), hc->ctx_size);
	sc[3] = 0;                                      /* (output only) */
	icc[ICC_ADD] = 1u << 0;
	unsigned entries = sc[0] >> 27;

	for (int i = 0; i < n; i++) {
		const struct usb_endpoint_desc *e = eps[i].ep;
		unsigned dci = dci_of(e->bEndpointAddress), type = EP_XFER(e->bmAttributes);
		struct pipe *p = pipe_get(hc, s, dci);
		if (!p)
			return -ENOMEM;
		unsigned mps = e->wMaxPacketSize & 0x7ff;
		unsigned burst = eps[i].ss ? eps[i].ss->bMaxBurst :
				 dev->speed == USB_SPEED_HIGH && type != EP_BULK ?
				 (e->wMaxPacketSize >> 11) & 3 : 0;
		unsigned esit = type == EP_INTERRUPT || type == EP_ISOCH ?
				(eps[i].ss ? eps[i].ss->wBytesPerInterval : mps * (burst + 1)) : 0;
		p->mps = mps;
		uint32_t *ep = IN_EP(hc, s, dci);
		ep[0] = EP_INTERVAL(ep_interval(dev, e)) | EP_ESIT_HI(esit);
		ep[1] = EP_CERR(type == EP_ISOCH ? 0 : 3) |
			EP_TYPE(e->bEndpointAddress & EP_IN ? EPT_IN(type) : EPT_OUT(type)) |
			EP_BURST(burst) | EP_MPS(mps);
		ep_dequeue(ep, &p->ring);
		ep[4] = EP_AVG_TRB(type == EP_BULK ? 3072 : esit ? esit : 8) | EP_ESIT_LO(esit);
		icc[ICC_ADD] |= 1u << dci;
		if (dci > entries)
			entries = dci;
	}
	sc[0] = (sc[0] & ~SLOT_ENTRIES(31)) | SLOT_ENTRIES(entries);
	if (hub) {
		sc[0] |= SLOT_HUB;
		sc[1] = (sc[1] & 0x00ffffff) | SLOT_NPORTS(hub->nports);
		if (dev->speed == USB_SPEED_HIGH)
			sc[2] = (sc[2] & ~SLOT_TTT(3)) | SLOT_TTT(hub->ttt);
	}
	unsigned type = n == 0 && hc->version > 0x95 ? T_EVALUATE : T_CONFIGURE;
	int code = command(hc, s->in_phys, TRB_TYPE(type) | TRB_SLOT(dev->slot), NULL);
	return code == CC_SUCCESS ? 0 : -EIO;
}

/* The device is gone (or not wanted): its slot goes, and its transfers fail. */
void xhci_disable(struct usb_dev *dev)
{
	struct xhci *hc = dev->hc;
	struct slot *s = &hc->slots[dev->slot];
	dev->gone = true;
	for (int i = 0; i < 32; i++)
		if (s->pipe[i] && s->pipe[i]->busy) {
			s->pipe[i]->busy->done = true;
			s->pipe[i]->busy = NULL;
		}
	pthread_cond_broadcast(&usb_cond);
	command(hc, 0, TRB_TYPE(T_DISABLE_SLOT) | TRB_SLOT(dev->slot), NULL);
	hc->dcbaa[dev->slot] = 0;
	s->dev = NULL;
}

/* ------------------------------------------------------------- setup */

/* Take the controller from the firmware (USB legacy support), if it has it. */
static void take_from_bios(struct xhci *hc, uint32_t hcc1)
{
	unsigned off = HCC1_XECP(hcc1) * 4;
	while (off) {
		uint32_t v = rd(hc->cap, off);
		if (XCAP_ID(v) == XCAP_LEGACY) {
			if (v & LEGACY_BIOS) {
				wr(hc->cap, off, v | LEGACY_OS);
				if (!wait_reg(hc->cap, off, LEGACY_BIOS, 0, 1000)) {
					syslog(LOG_NOTICE, "usb%d: the firmware keeps the controller; taking it",
					       hc->index);
					wr(hc->cap, off, (rd(hc->cap, off) & ~LEGACY_BIOS) | LEGACY_OS);
				}
			}
			/* No more SMIs for the firmware; clear those pending. */
			uint32_t ctl = rd(hc->cap, off + 4);
			wr(hc->cap, off + 4, (ctl & (0x7u << 1 | 0xffu << 5 | 0x7u << 17)) |
					     0x7u << 29);
			return;
		}
		unsigned next = XCAP_NEXT(v) * 4;
		off = next ? off + next : 0;
	}
}

/*
 * Intel's 7 and 8 series chipsets give their ports to the EHCI
 * controllers until told otherwise: give each port that can be the
 * xHCI's to it.
 */
static void intel_route_ports(struct xhci *hc)
{
	if (hc->pci.vendor != 0x8086)
		return;
	pci_write32(&hc->pci, 0xd8, pci_read32(&hc->pci, 0xdc));  /* USB3_PSSEN = USB3PRM */
	pci_write32(&hc->pci, 0xd0, pci_read32(&hc->pci, 0xd4));  /* XUSB2PR = XUSB2PRM */
}

struct xhci *xhci_init(struct pci_dev *pci, int index, int irq_ep, uint64_t irq_bit)
{
	struct xhci *hc = calloc(1, sizeof(*hc));
	if (!hc || !(hc->cap = pci_map_bar(pci, 0, MAP_UNCACHED, NULL))) {
		pci_release(pci);
		free(hc);
		return NULL;
	}
	hc->pci = *pci;
	hc->index = index;
	pci_write16(pci, PCI_COMMAND,
		    pci_read16(pci, PCI_COMMAND) | PCI_CMD_MEMORY | PCI_CMD_MASTER);
	hc->op = hc->cap + (rd(hc->cap, CAP_CAPLENGTH) & 0xff);
	hc->rt = hc->cap + (rd(hc->cap, CAP_RTSOFF) & ~0x1fu);
	hc->db = (volatile uint32_t *)(hc->cap + (rd(hc->cap, CAP_DBOFF) & ~0x3u));
	hc->version = rd(hc->cap, CAP_CAPLENGTH) >> 16;
	uint32_t hcs1 = rd(hc->cap, CAP_HCSPARAMS1), hcs2 = rd(hc->cap, CAP_HCSPARAMS2);
	uint32_t hcc1 = rd(hc->cap, CAP_HCCPARAMS1);
	hc->nslots = HCS1_SLOTS(hcs1) < MAX_SLOTS ? HCS1_SLOTS(hcs1) : MAX_SLOTS;
	hc->nports = HCS1_PORTS(hcs1);
	hc->ctx_size = hcc1 & HCC1_CSZ ? 64 : 32;
	if (!(hcc1 & HCC1_AC64))
		syslog(LOG_ERR, "usb%d: only 32-bit DMA addresses: not supported", index);

	take_from_bios(hc, hcc1);
	intel_route_ports(hc);

	/* Stop it, and reset it. */
	if (!(rd(hc->op, OP_USBSTS) & STS_HCH)) {
		wr(hc->op, OP_USBCMD, rd(hc->op, OP_USBCMD) & ~CMD_RUN);
		wait_reg(hc->op, OP_USBSTS, STS_HCH, STS_HCH, 100);
	}
	wr(hc->op, OP_USBCMD, CMD_HCRST);
	if (!wait_reg(hc->op, OP_USBCMD, CMD_HCRST, 0, 2000) ||
	    !wait_reg(hc->op, OP_USBSTS, STS_CNR, 0, 2000)) {
		syslog(LOG_ERR, "usb%d: the controller does not reset", index);
		goto fail;
	}

	/* Device contexts, scratchpad pages, the command and event rings. */
	wr(hc->op, OP_CONFIG, hc->nslots);
	hc->dcbaa = xhci_dma(hc, PAGE, &hc->dcbaa_phys);
	if (!hc->dcbaa || !ring_init(hc, &hc->cmd))
		goto nomem;
	unsigned nscratch = HCS2_SCRATCH(hcs2);
	if (nscratch) {
		uint64_t array_phys, page_phys;
		uint64_t *array = xhci_dma(hc, nscratch * 8, &array_phys);
		if (!array)
			goto nomem;
		for (unsigned i = 0; i < nscratch; i++) {
			if (!xhci_dma(hc, PAGE, &page_phys))
				goto nomem;
			array[i] = page_phys;
		}
		hc->dcbaa[0] = array_phys;
	}
	wr64(hc->op, OP_DCBAAP, hc->dcbaa_phys);
	wr64(hc->op, OP_CRCR, hc->cmd.phys | CRCR_RCS);

	uint64_t erst_phys;
	uint64_t *erst = xhci_dma(hc, 64, &erst_phys);
	hc->ev = xhci_dma(hc, PAGE, &hc->ev_phys);
	if (!erst || !hc->ev)
		goto nomem;
	erst[0] = hc->ev_phys;
	erst[1] = EVENT_TRBS;
	hc->ev_cycle = 1;
	wr(hc->rt, RT_ERSTSZ, 1);
	wr64(hc->rt, RT_ERDP, hc->ev_phys);
	wr64(hc->rt, RT_ERSTBA, erst_phys);
	wr(hc->rt, RT_IMOD, 160);                       /* 40 us between interrupts */
	wr(hc->rt, RT_IMAN, IMAN_IE);
	if (pci_enable_msi(pci, irq_ep, irq_bit) < 0)
		syslog(LOG_WARNING, "usb%d: no MSI, polling", index);

	wr(hc->op, OP_USBCMD, CMD_RUN | CMD_INTE);
	if (!wait_reg(hc->op, OP_USBSTS, STS_HCH, 0, 100)) {
		syslog(LOG_ERR, "usb%d: the controller does not run", index);
		goto fail;
	}

	/* Power the ports (they may be off after a reset), and give them time. */
	if (hcc1 & HCC1_PPC) {
		for (unsigned p = 1; p <= hc->nports; p++)
			wr(hc->op, OP_PORTSC(p), (portsc(hc, p) & PORT_KEEP) | PORT_PP);
		usb_sleep(100);
	}
	syslog(LOG_INFO, "usb%d: xHCI %x.%02x, %u ports, %u slots", index, hc->version >> 8,
	       hc->version & 0xff, hc->nports, hc->nslots);
	return hc;
nomem:
	syslog(LOG_ERR, "usb%d: no DMA memory", index);
fail:
	/* (Its DMA memory stays: the controller may still own it.) */
	wr(hc->op, OP_USBCMD, 0);
	pci_release(&hc->pci);
	free(hc);
	return NULL;
}
