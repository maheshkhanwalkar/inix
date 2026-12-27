/*
 * usb: the USB driver.
 *
 * It drives the xHCI controllers on the PCI bus (xhci.c), finds the
 * devices on their ports and on the ports of hubs, and gives each
 * interface it knows to its driver: keyboards and mice (hid.c) send
 * their events to the seat, and disks (msc.c) are served as blk/usb0,
 * ... (and blk/boot, if the system was loaded from one).
 *
 * Three threads:
 *   - the event thread takes the controllers' events (on their
 *     interrupts, notifications on one endpoint), ends transfers and
 *     commands, and makes keys repeat;
 *   - the explore thread looks at ports when something changed (a root
 *     port's event, a hub's interrupt endpoint), and attaches and
 *     detaches devices;
 *   - the main thread looks at every port once and waits for the
 *     devices there, so that the disks are there when we announce
 *     (init starts us with the disk drivers), then serves the disks.
 *
 * Disks are served only if they are there at the start: the block
 * service (libblk) names its devices once.  Keyboards and mice come and
 * go.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <time.h>
#include <inix/ipc.h>
#include <inix/pci.h>
#include <inix/spawn.h>
#include <inix/sys.h>
#include <inix/thread.h>
#include "usb.h"

#define MAX_HCS         4
#define MAX_ROOT_PORTS  64
#define SETTLE_MS       1000            /* for devices to show up at the start */

/* Hub requests' features (port status bits are below them). */
#define PORT_CONNECTION   0
#define PORT_ENABLE       1
#define PORT_RESET        4
#define PORT_POWER        8
#define C_PORT_CONNECTION 16
#define C_PORT_ENABLE     17
#define C_PORT_OVER_CURRENT 19
#define C_PORT_RESET      20
#define C_PORT_LINK_STATE 25            /* (SuperSpeed) */
#define C_PORT_CONFIG_ERROR 26
#define C_BH_PORT_RESET   29
#define PS_LOW_SPEED      (1u << 9)     /* (USB 2.0 hubs' port status) */
#define PS_HIGH_SPEED     (1u << 10)

pthread_mutex_t usb_lock = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t usb_cond;
static pthread_cond_t explore_cond;
static bool explore_wanted;
bool usb_started;

static struct xhci *hcs[MAX_HCS];
static int nhcs;
static struct usb_dev *root[MAX_HCS][MAX_ROOT_PORTS + 1];
static int irq_ep;

bool usb_wait(uint64_t deadline)
{
	if (deadline == UINT64_MAX) {
		pthread_cond_wait(&usb_cond, &usb_lock);
		return true;
	}
	if (sys_clock() >= deadline)
		return false;
	struct timespec ts = { deadline / 1000000000, deadline % 1000000000 };
	pthread_cond_timedwait(&usb_cond, &usb_lock, &ts);
	return sys_clock() < deadline;
}

void usb_sleep(unsigned ms)
{
	pthread_mutex_unlock(&usb_lock);
	sys_sleep(ms * 1000000ull);
	pthread_mutex_lock(&usb_lock);
}

void usb_explore_soon(void)
{
	explore_wanted = true;
	pthread_cond_signal(&explore_cond);
}

/* A string descriptor (US English), as ASCII, or "" if there is none. */
static void get_string(struct usb_dev *dev, unsigned index, char *out, size_t size)
{
	uint8_t b[128];
	out[0] = '\0';
	if (!index)
		return;
	int n = usb_control(dev, RT_IN, REQ_GET_DESCRIPTOR, DESC_STRING << 8 | index, 0x0409,
			    b, sizeof(b));
	if (n < 2 || b[1] != DESC_STRING)
		return;
	if (n > b[0])
		n = b[0];
	size_t j = 0;
	for (int i = 2; i + 1 < n && j + 1 < size; i += 2)
		out[j++] = b[i + 1] || b[i] < 0x20 || b[i] > 0x7e ? '?' : b[i];
	while (j && out[j - 1] == ' ')
		j--;
	out[j] = '\0';
}

/* -------------------------------------------------------------- hubs */

static int hub_request(struct usb_dev *h, uint8_t req, uint16_t feature, uint16_t port)
{
	return usb_control(h, RT_CLASS | RT_OTHER, req, feature, port, NULL, 0);
}

static int port_status(struct usb_dev *h, int port, uint16_t *status, uint16_t *change)
{
	uint8_t b[4];
	int r = usb_control(h, RT_IN | RT_CLASS | RT_OTHER, REQ_GET_STATUS, 0, port, b, 4);
	if (r < 4)
		return r < 0 ? r : -EIO;
	*status = b[0] | b[1] << 8;
	*change = b[2] | b[3] << 8;
	return 0;
}

/* The hub's interrupt endpoint said which of its ports changed. */
static void hub_changed(struct usb_dev *h, void *ctx, int result)
{
	if (result >= 0 && !h->gone) {
		h->hub->changed = true;
		usb_explore_soon();
	}
}

static void hub_arm(struct usb_dev *h)
{
	struct usb_hub *hub = h->hub;
	if (!h->gone)
		usb_intr(h, hub->status_ep, hub->status_phys, hub->status_len, hub_changed, NULL);
}

/*
 * A hub's own setup, its endpoint configured: its descriptor, the slot
 * made a hub's, its ports powered.
 */
static int hub_attach(struct usb_dev *h, const struct usb_endpoint_desc *in)
{
	uint8_t d[12];
	bool ss = h->speed >= USB_SPEED_SUPER;
	int n = usb_control(h, RT_IN | RT_CLASS | RT_DEVICE, REQ_GET_DESCRIPTOR,
			    (ss ? DESC_SS_HUB : DESC_HUB) << 8, 0, d, sizeof(d));
	if (n < 7)
		return -EIO;
	struct usb_hub *hub = calloc(1, sizeof(*hub));
	if (!hub)
		return -ENOMEM;
	hub->ss = ss;
	hub->nports = d[2] > HUB_MAX_PORTS ? HUB_MAX_PORTS : d[2];
	hub->power_ms = d[5] * 2;
	hub->status_ep = in->bEndpointAddress;
	hub->status_len = (d[2] + 8) / 8;
	hub->status = xhci_dma(h->hc, 64, &hub->status_phys);
	h->hub = hub;
	if (!hub->status)
		return -ENOMEM;

	struct usb_hub_info info = { .nports = hub->nports, .ttt = (d[3] >> 5) & 3 };
	if (xhci_configure(h, NULL, 0, &info) < 0)
		return -EIO;
	if (ss && usb_control(h, RT_CLASS | RT_DEVICE, REQ_SET_HUB_DEPTH, h->depth, 0,
			      NULL, 0) < 0)
		return -EIO;
	for (unsigned p = 1; p <= hub->nports; p++)
		hub_request(h, REQ_SET_FEATURE, PORT_POWER, p);
	usb_sleep(hub->power_ms + 20);
	syslog(LOG_INFO, "%s: hub, %u ports", h->name, hub->nports);
	return 0;
}

static void attach(struct xhci *hc, struct usb_dev *parent, int port, int speed,
		   struct usb_dev **where);
static void detach(struct usb_dev *dev);

/* Reset a hub's port with a device on it; the device's speed, or -errno. */
static int hub_port_reset(struct usb_dev *h, int port)
{
	uint16_t status, change;
	if (hub_request(h, REQ_SET_FEATURE, PORT_RESET, port) < 0)
		return -EIO;
	uint64_t end = sys_clock() + 500000000ull;
	do {
		usb_sleep(10);
		if (port_status(h, port, &status, &change) < 0)
			return -EIO;
	} while (!(change & (1u << 4)) && sys_clock() < end);
	hub_request(h, REQ_CLEAR_FEATURE, C_PORT_RESET, port);
	if (h->hub->ss)
		hub_request(h, REQ_CLEAR_FEATURE, C_BH_PORT_RESET, port);
	usb_sleep(10);                          /* (reset recovery) */
	if (!(status & (1u << PORT_ENABLE)))
		return -EIO;
	if (h->hub->ss)
		return USB_SPEED_SUPER;
	return status & PS_LOW_SPEED ? USB_SPEED_LOW :
	       status & PS_HIGH_SPEED ? USB_SPEED_HIGH : USB_SPEED_FULL;
}

/* Look at a hub's ports (all of them: it is new, or said one changed). */
static void explore_hub(struct usb_dev *h)
{
	struct usb_hub *hub = h->hub;
	hub->changed = false;
	for (unsigned p = 1; p <= hub->nports && !h->gone; p++) {
		uint16_t status, change;
		if (port_status(h, p, &status, &change) < 0)
			continue;
		static const uint16_t clear[] = {
			C_PORT_CONNECTION, C_PORT_ENABLE, 0, C_PORT_OVER_CURRENT, C_PORT_RESET,
			C_BH_PORT_RESET, C_PORT_LINK_STATE, C_PORT_CONFIG_ERROR,
		};
		for (unsigned b = 0; b < 8; b++)
			if ((change & (1u << b)) && clear[b])
				hub_request(h, REQ_CLEAR_FEATURE, clear[b], p);
		bool conn = status & (1u << PORT_CONNECTION);
		struct usb_dev **child = &hub->child[p];
		if (*child && (!conn || (change & 1))) {
			detach(*child);
			*child = NULL;
		}
		if (!*child && conn) {
			usb_sleep(100);         /* (debounce) */
			int speed = hub_port_reset(h, p);
			if (speed > 0)
				attach(h->hc, h, p, speed, child);
		}
	}
	for (unsigned p = 1; p <= hub->nports && !h->gone; p++)
		if (hub->child[p] && hub->child[p]->hub && hub->child[p]->hub->changed)
			explore_hub(hub->child[p]);
	hub_arm(h);
}

/* ----------------------------------------------------------- devices */

/* The interfaces we have drivers for, and their endpoints. */
#define MAX_EPS 16
struct found {
	struct usb_ep_info eps[MAX_EPS];
	int neps;
	const struct usb_interface_desc *intf[4];
	const struct usb_endpoint_desc *in[4], *out[4];
	int nintf;
};

static void find_interfaces(struct usb_dev *dev, const uint8_t *cfg, int len, struct found *f)
{
	const struct usb_interface_desc *cur = NULL;
	int ci = -1;
	for (int off = 0; off + 2 <= len && cfg[off] >= 2; off += cfg[off]) {
		const uint8_t *d = cfg + off;
		if (off + d[0] > len)
			break;
		if (d[1] == DESC_INTERFACE && d[0] >= sizeof(struct usb_interface_desc)) {
			cur = (const void *)d;
			ci = -1;
			if (cur->bAlternateSetting != 0 || f->nintf == 4)
				continue;
			bool hub = cur->bInterfaceClass == CLASS_HUB;
			if (hub || hid_probe(dev, cur) || msc_probe(dev, cur)) {
				ci = f->nintf++;
				f->intf[ci] = cur;
			}
		} else if (d[1] == DESC_ENDPOINT && ci >= 0 && f->neps < MAX_EPS &&
			   d[0] >= sizeof(struct usb_endpoint_desc)) {
			const struct usb_endpoint_desc *e = (const void *)d;
			f->eps[f->neps].ep = e;
			f->eps[f->neps].ss = NULL;
			if (off + d[0] + 6 <= len && cfg[off + d[0] + 1] == DESC_SS_COMPANION)
				f->eps[f->neps].ss = (const void *)(cfg + off + d[0]);
			f->neps++;
			if (e->bEndpointAddress & EP_IN) {
				if (!f->in[ci])
					f->in[ci] = e;
			} else if (!f->out[ci]) {
				f->out[ci] = e;
			}
		}
	}
}

static const char *speed_name(int speed)
{
	static const char *const names[] = { "?", "full", "low", "high", "super", "super+" };
	return names[speed >= 0 && speed <= 5 ? speed : 0];
}

/*
 * A device on a port, reset: its address, its first configuration, and
 * the drivers for its interfaces.  It goes in *where (its hub's place
 * for it), unless nothing could be done with it.
 */
static void attach(struct xhci *hc, struct usb_dev *parent, int port, int speed,
		   struct usb_dev **where)
{
	struct usb_dev *dev = xhci_address(hc, parent, port, speed);
	if (!dev)
		return;
	if (parent)
		snprintf(dev->name, sizeof(dev->name), "%.24s.%d", parent->name, port);
	else
		snprintf(dev->name, sizeof(dev->name), "usb%d.%d", xhci_index(hc), port);
	*where = dev;

	char product[48];
	get_string(dev, dev->desc.iProduct, product, sizeof(product));
	syslog(LOG_INFO, "%s: %04x:%04x %s(%s speed)", dev->name, dev->desc.idVendor,
	       dev->desc.idProduct, product[0] ? strcat(product, " ") : "",
	       speed_name(speed));

	/* The first configuration, whole (as much of it as fits a page). */
	static uint8_t cfg[4096];
	struct usb_config_desc c;
	if (usb_control(dev, RT_IN, REQ_GET_DESCRIPTOR, DESC_CONFIG << 8, 0, &c, sizeof(c)) <
	    (int)sizeof(c))
		goto fail;
	int len = c.wTotalLength < sizeof(cfg) ? c.wTotalLength : sizeof(cfg);
	len = usb_control(dev, RT_IN, REQ_GET_DESCRIPTOR, DESC_CONFIG << 8, 0, cfg, len);
	if (len < (int)sizeof(c))
		goto fail;
	struct found f = { 0 };
	find_interfaces(dev, cfg, len, &f);
	if (f.nintf == 0) {
		syslog(LOG_INFO, "%s: nothing we have a driver for", dev->name);
		return;                 /* (kept: its port is taken) */
	}
	if (xhci_configure(dev, f.eps, f.neps, NULL) < 0 ||
	    usb_control(dev, RT_DEVICE, REQ_SET_CONFIG, c.bConfigurationValue, 0, NULL, 0) < 0)
		goto fail;

	for (int i = 0; i < f.nintf; i++) {
		const struct usb_interface_desc *in = f.intf[i];
		if (in->bInterfaceClass == CLASS_HUB) {
			if (!f.in[i] || hub_attach(dev, f.in[i]) < 0)
				goto fail;
			explore_hub(dev);
		} else if (hid_probe(dev, in)) {
			if (f.in[i])
				hid_attach(dev, in, f.in[i]);
		} else if (msc_probe(dev, in)) {
			if (f.in[i] && f.out[i])
				msc_attach(dev, in, f.in[i], f.out[i]);
		}
	}
	return;
fail:
	syslog(LOG_WARNING, "%s: does not answer as it should", dev->name);
	/* (Kept: its port is taken, until it is unplugged.) */
}

static void detach(struct usb_dev *dev)
{
	if (dev->hub)
		for (unsigned p = 1; p <= dev->hub->nports; p++)
			if (dev->hub->child[p]) {
				detach(dev->hub->child[p]);
				dev->hub->child[p] = NULL;
			}
	syslog(LOG_INFO, "%s: gone", dev->name);
	hid_detach(dev);
	xhci_disable(dev);
	/* (The device stays: a disk's driver may still look at it.) */
}

/* Look at the root ports, and at the hubs that said something changed. */
static void explore(void)
{
	for (int i = 0; i < nhcs; i++) {
		struct xhci *hc = hcs[i];
		unsigned n = xhci_ports(hc) < MAX_ROOT_PORTS ? xhci_ports(hc) : MAX_ROOT_PORTS;
		for (unsigned p = 1; p <= n; p++) {
			bool changed = xhci_port_changed(hc, p);
			bool conn = xhci_port_connected(hc, p);
			struct usb_dev **dev = &root[i][p];
			if (*dev && (!conn || changed)) {
				detach(*dev);
				*dev = NULL;
			}
			if (!*dev && conn) {
				usb_sleep(100);         /* (debounce) */
				int speed = xhci_port_reset(hc, p);
				if (speed > 0)
					attach(hc, NULL, p, speed, dev);
				xhci_port_changed(hc, p);       /* (the reset's own) */
			}
			if (*dev && (*dev)->hub && (*dev)->hub->changed)
				explore_hub(*dev);
		}
	}
}

/* ----------------------------------------------------------- threads */

static void event_thread(void *arg)
{
	(void)arg;
	for (;;) {
		pthread_mutex_lock(&usb_lock);
		for (int i = 0; i < nhcs; i++)
			xhci_events(hcs[i]);
		uint64_t next = hid_tick(sys_clock());
		pthread_mutex_unlock(&usb_lock);

		/* (Without MSI, every 10 ms: the controllers' events are polled.) */
		uint64_t poll = sys_clock() + 10000000ull;
		struct ipc_msg m = { 0 };
		ipc_recv_until(irq_ep, next < poll ? next : poll, &m);
	}
}

static void explore_thread(void *arg)
{
	(void)arg;
	pthread_mutex_lock(&usb_lock);
	for (;;) {
		while (!explore_wanted)
			pthread_cond_wait(&explore_cond, &usb_lock);
		explore_wanted = false;
		explore();
	}
}

int main(void)
{
	openlog(NULL, 0, LOG_KERN);
	int ep = sys_endpoint_create();
	irq_ep = sys_endpoint_create();
	if (ep < 0 || irq_ep < 0)
		return 1;
	pthread_condattr_t ca;
	pthread_condattr_init(&ca);
	pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
	pthread_cond_init(&usb_cond, &ca);
	pthread_cond_init(&explore_cond, NULL);
	hid_init(startup_handle("seat"));

	pthread_mutex_lock(&usb_lock);
	/* Serial bus (0x0c), USB (0x03), xHCI (0x30). */
	struct pci_dev dev = { 0 };
	while (nhcs < MAX_HCS && pci_find_class(0x0c, 0x03, 0x30, &dev)) {
		struct xhci *hc = xhci_init(&dev, nhcs, irq_ep, 1ull << nhcs);
		if (hc)
			hcs[nhcs++] = hc;
	}
	if (nhcs == 0)
		return 1;
	if (thread_create(event_thread, NULL, 0) < 0)
		return 1;

	/*
	 * What is there at the start: every port, then again as long as
	 * ports change, for a while (a SuperSpeed link may come up late,
	 * a hub's ports after it).
	 */
	explore();
	uint64_t end = sys_clock() + SETTLE_MS * 1000000ull;
	while (sys_clock() < end) {
		usb_sleep(50);
		if (explore_wanted) {
			explore_wanted = false;
			explore();
		}
	}
	usb_started = true;
	pthread_mutex_unlock(&usb_lock);
	if (thread_create(explore_thread, NULL, 0) < 0)
		return 1;
	return msc_serve(ep);
}
