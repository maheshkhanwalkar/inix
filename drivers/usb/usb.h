/*
 * usb: the USB driver's parts (drivers/usb), and what USB 2.0 and 3.x
 * define that they share: descriptors, requests, speeds.
 *
 *   usb.c    devices: enumeration, hubs, the driver's threads, main
 *   xhci.c   the host controller (xHCI): rings, slots, transfers
 *   hid.c    keyboards and mice (HID's boot protocol), for the seat
 *   msc.c    disks (mass storage: bulk-only transport, SCSI), for libblk
 *
 * One lock (usb_lock) covers all of it.  Whoever waits for a transfer
 * or command waits on usb_cond, which lets the lock go meanwhile.
 */
#ifndef _USB_H_
#define _USB_H_

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

/* Speeds, as xHCI numbers them by default (PORTSC's Port Speed). */
#define USB_SPEED_FULL       1
#define USB_SPEED_LOW        2
#define USB_SPEED_HIGH       3
#define USB_SPEED_SUPER      4
#define USB_SPEED_SUPER_PLUS 5

/* Descriptor types. */
#define DESC_DEVICE        1
#define DESC_CONFIG        2
#define DESC_STRING        3
#define DESC_INTERFACE     4
#define DESC_ENDPOINT      5
#define DESC_SS_COMPANION  0x30
#define DESC_HUB           0x29
#define DESC_SS_HUB        0x2a

/* Requests (bRequest), and bmRequestType's parts. */
#define REQ_GET_STATUS     0
#define REQ_CLEAR_FEATURE  1
#define REQ_SET_FEATURE    3
#define REQ_GET_DESCRIPTOR 6
#define REQ_SET_CONFIG     9
#define REQ_SET_HUB_DEPTH  12           /* (SuperSpeed hubs) */
#define RT_IN              0x80
#define RT_CLASS           0x20
#define RT_DEVICE          0x00
#define RT_INTERFACE       0x01
#define RT_ENDPOINT        0x02
#define RT_OTHER           0x03         /* (a hub's port) */
#define FEATURE_ENDPOINT_HALT 0

/* Classes. */
#define CLASS_HID          3
#define CLASS_MASS_STORAGE 8
#define CLASS_HUB          9

/* Endpoints: bEndpointAddress, bmAttributes. */
#define EP_IN              0x80
#define EP_NUM(addr)       ((addr) & 0xf)
#define EP_XFER(attr)      ((attr) & 3)
#define EP_CONTROL         0
#define EP_ISOCH           1
#define EP_BULK            2
#define EP_INTERRUPT       3

struct usb_device_desc {
	uint8_t  bLength, bDescriptorType;
	uint16_t bcdUSB;
	uint8_t  bDeviceClass, bDeviceSubClass, bDeviceProtocol, bMaxPacketSize0;
	uint16_t idVendor, idProduct, bcdDevice;
	uint8_t  iManufacturer, iProduct, iSerialNumber, bNumConfigurations;
} __attribute__((packed));

struct usb_config_desc {
	uint8_t  bLength, bDescriptorType;
	uint16_t wTotalLength;
	uint8_t  bNumInterfaces, bConfigurationValue, iConfiguration, bmAttributes, bMaxPower;
} __attribute__((packed));

struct usb_interface_desc {
	uint8_t bLength, bDescriptorType;
	uint8_t bInterfaceNumber, bAlternateSetting, bNumEndpoints;
	uint8_t bInterfaceClass, bInterfaceSubClass, bInterfaceProtocol, iInterface;
} __attribute__((packed));

struct usb_endpoint_desc {
	uint8_t  bLength, bDescriptorType;
	uint8_t  bEndpointAddress, bmAttributes;
	uint16_t wMaxPacketSize;
	uint8_t  bInterval;
} __attribute__((packed));

struct usb_ss_companion_desc {
	uint8_t  bLength, bDescriptorType;
	uint8_t  bMaxBurst, bmAttributes;
	uint16_t wBytesPerInterval;
} __attribute__((packed));

/* An endpoint to configure: its descriptor, and its companion (SuperSpeed). */
struct usb_ep_info {
	const struct usb_endpoint_desc *ep;
	const struct usb_ss_companion_desc *ss;     /* or NULL */
};

/* What makes a device a hub, for its slot (xhci_configure). */
struct usb_hub_info {
	unsigned nports;
	unsigned ttt;                   /* TT think time, 0-3 (high speed hubs) */
};

struct xhci;
struct usb_dev;
struct usb_xfer;

/* An interrupt transfer's end: result is the bytes moved, or -errno. */
typedef void (*usb_intr_fn)(struct usb_dev *dev, void *ctx, int result);

/* A hub's ports and what is on them. */
#define HUB_MAX_PORTS 15                /* (a route string's nibble) */
struct usb_hub {
	unsigned nports;
	bool ss;                        /* a SuperSpeed hub */
	unsigned power_ms;              /* from power on to power good */
	uint8_t *status;                /* its interrupt endpoint's buffer (DMA) */
	uint64_t status_phys;
	uint8_t status_ep;
	unsigned status_len;
	bool changed;                   /* that endpoint said so */
	struct usb_dev *child[HUB_MAX_PORTS + 1];
};

struct usb_dev {
	struct xhci *hc;
	int slot;
	int speed;                      /* USB_SPEED_* */
	struct usb_dev *parent;         /* its hub (NULL: on a root port) */
	int port;                       /* on its hub, or the root port */
	int root_port;
	int depth;                      /* hubs between it and the root port */
	uint32_t route;                 /* the route string */
	int tt_slot, tt_port;           /* its transaction translator's hub */
	unsigned mps0;                  /* endpoint 0's packet size */
	bool gone;                      /* unplugged: every transfer fails */
	struct usb_device_desc desc;
	uint8_t *buf;                   /* a page for control transfers (DMA) */
	uint64_t buf_phys;
	struct usb_hub *hub;            /* if it is a hub */
	char name[32];                  /* "usb1.2.3": controller, ports */
	void *drv[4];                   /* its interfaces' drivers' state */
};

extern pthread_mutex_t usb_lock;
extern pthread_cond_t usb_cond;
extern bool usb_started;                /* the start's devices are attached */

/* Wait on usb_cond (holding usb_lock) until deadline (sys_clock()); false then. */
bool usb_wait(uint64_t deadline);
/* Sleep, letting usb_lock go meanwhile. */
void usb_sleep(unsigned ms);
/* Something changed on a port or hub: look again (usb.c's explore thread). */
void usb_explore_soon(void);

/* xhci.c (with usb_lock held). */
struct pci_dev;
struct xhci *xhci_init(struct pci_dev *pci, int index, int irq_ep, uint64_t irq_bit);
void xhci_events(struct xhci *hc);
unsigned xhci_ports(struct xhci *hc);
int xhci_index(struct xhci *hc);
/* A root port's state: connected, and its speed, after a reset if it needs one. */
bool xhci_port_connected(struct xhci *hc, int port);
bool xhci_port_changed(struct xhci *hc, int port);
int xhci_port_reset(struct xhci *hc, int port);         /* its speed, or -errno */
struct usb_dev *xhci_address(struct xhci *hc, struct usb_dev *parent, int port,
			     int speed);
int xhci_configure(struct usb_dev *dev, const struct usb_ep_info *eps, int n,
		   const struct usb_hub_info *hub);
void xhci_disable(struct usb_dev *dev);
void *xhci_dma(struct xhci *hc, size_t size, uint64_t *phys);
int usb_control(struct usb_dev *dev, uint8_t type, uint8_t req, uint16_t value,
		uint16_t index, void *data, uint16_t len);
int usb_bulk(struct usb_dev *dev, uint8_t ep, uint64_t phys, uint32_t len,
	     uint64_t timeout_ns);
int usb_intr(struct usb_dev *dev, uint8_t ep, uint64_t phys, uint32_t len,
	     usb_intr_fn fn, void *ctx);
int usb_clear_halt(struct usb_dev *dev, uint8_t ep);

/* hid.c, msc.c: does the interface look like theirs; take it. */
bool hid_probe(struct usb_dev *dev, const struct usb_interface_desc *intf);
int hid_attach(struct usb_dev *dev, const struct usb_interface_desc *intf,
	       const struct usb_endpoint_desc *in);
void hid_detach(struct usb_dev *dev);
uint64_t hid_tick(uint64_t now);        /* key repeat; the next time to call it */
void hid_init(int seat);
bool msc_probe(struct usb_dev *dev, const struct usb_interface_desc *intf);
int msc_attach(struct usb_dev *dev, const struct usb_interface_desc *intf,
	       const struct usb_endpoint_desc *in, const struct usb_endpoint_desc *out);
int msc_serve(int ep);

#endif
